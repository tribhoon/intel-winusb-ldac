<#
.SYNOPSIS
  Copies the headset's BR/EDR link key between Windows' Bluetooth stack and LdacSource
  (BTstack), so switching the AX201 between the two needs no re-pairing.

.DESCRIPTION
  Both stacks use the same adapter address, so the headset keeps one link key for "this PC".
  Whichever stack paired last holds the key the headset knows; this script copies it to the
  other stack.

    -ToBtstack (default)  Windows' key -> usermode\out\btstack_<adapter>.tlv
    -ToWindows            BTstack's key -> HKLM\...\BTHPORT\Parameters\Keys\<adapter>
    -Show                 Prints a fingerprint of both keys and whether they match. No changes.

  Windows keeps the key in a registry value only SYSTEM can read. The script doesn't change
  that ACL: it enables the administrator's SeBackupPrivilege / SeRestorePrivilege and opens the
  key with REG_OPTION_BACKUP_RESTORE, the way backup programs do.

  Run it elevated, with LdacSource closed (BTstack keeps the .tlv file open without sharing).
  -ToWindows is best run while the AX201 is on WinUSB (before revert.ps1): Windows' stack reads
  the key when it starts.

.EXAMPLE
  .\sync-link-key.ps1 -Show
.EXAMPLE
  .\sync-link-key.ps1              # before LdacSource: give BTstack Windows' key
.EXAMPLE
  .\sync-link-key.ps1 -ToWindows   # after LdacSource re-paired: give Windows BTstack's key
#>
[CmdletBinding(DefaultParameterSetName = 'ToBtstack')]
param(
    [Parameter(ParameterSetName = 'ToBtstack')] [switch] $ToBtstack,
    [Parameter(ParameterSetName = 'ToWindows')] [switch] $ToWindows,
    [Parameter(ParameterSetName = 'Show')]      [switch] $Show,

    # Headset address. Default: the tray's headset (Headset= in out\LdacSource.ini).
    [string] $Device,

    # Adapter address. Default: from the one out\btstack_<adapter>.tlv.
    [string] $Adapter,

    # BTstack's TLV file. Default: usermode\out\btstack_<adapter>.tlv.
    [string] $Tlv,

    # BTstack link key type to store with an imported key. Default: keep the type already
    # stored for the headset, else 4 (unauthenticated, P-192: what "just works" pairing with
    # the H1 produces; the H1 doesn't do Secure Connections). 7 = unauthenticated P-256.
    [ValidateSet(4, 5, 7, 8)] [int] $KeyType = 0,

    # Reverses the 16 key bytes while copying. Only if a copied key is refused and a
    # byte-order mix-up is suspected; both stores are expected to hold HCI (wire) order.
    [switch] $ReverseKey,

    # -ToWindows: write the value even if Windows has never paired the headset. Windows still
    # needs its device entry, so this rarely helps.
    [switch] $Force
)

$ErrorActionPreference = 'Stop'

# ---------------------------------------------------------------------------------------------
# Addresses

function ConvertTo-BdAddr([string] $text) {
    $hex = ($text -replace '[:\-\s]', '').ToLowerInvariant()
    if ($hex -notmatch '^[0-9a-f]{12}$') { throw "Not a Bluetooth address: '$text'" }
    [byte[]] $b = for ($i = 0; $i -lt 12; $i += 2) { [Convert]::ToByte($hex.Substring($i, 2), 16) }
    , $b   # MSB first, the way BTstack's bd_addr_t and the text form hold it
}

function ConvertTo-HexText([byte[]] $b, [string] $sep = '') { ($b | ForEach-Object { $_.ToString('x2') }) -join $sep }

function Get-KeyFingerprint([byte[]] $key) {
    if (-not $key) { return '(none)' }
    # Enough to compare the two stores without printing the key.
    $sha = [Security.Cryptography.SHA256]::Create()
    try { (ConvertTo-HexText ($sha.ComputeHash($key)[0..3])) } finally { $sha.Dispose() }
}

# ---------------------------------------------------------------------------------------------
# BTstack TLV store (platform\windows\btstack_tlv_windows.c)
#
# File: 8-byte header "BTstack\0", then an append-only log of entries:
#   tag (u32 big endian), len (u32 big endian), value (len bytes).
# A later entry for the same tag replaces an earlier one; len 0 deletes the tag.
#
# Link keys (src\classic\btstack_link_key_db_tlv.c) use tags 'B','T','L',index for index
# 0..NVM_NUM_LINK_KEYS-1, each holding a link_key_nvm_t as MSVC x64 lays it out (32 bytes):
#   0  u32 seq_nr (little endian, "least recently stored" eviction)
#   4  bd_addr[6]  (MSB first)
#   10 link_key[16] (HCI order, as in HCI Link Key Notification / Request Reply)
#   26 2 bytes padding
#   28 link_key_type_t (enum -> u32 little endian)

$TlvMagic      = [Text.Encoding]::ASCII.GetBytes('BTstack')
$TlvMaxValue   = 2048
$BtlTagBase    = [uint32] 0x42544C00     # 'B''T''L' 0
$LinkKeyEntry  = 32

function Read-BtstackTlv([string] $path) {
    # Returns the live entries as an ordered dictionary tag -> byte[] (the log replayed).
    $entries = [ordered] @{}
    if (-not (Test-Path -LiteralPath $path)) { return $entries }
    [byte[]] $f = [IO.File]::ReadAllBytes($path)
    if ($f.Length -lt 8 -or -not [Linq.Enumerable]::SequenceEqual([byte[]] $f[0..6], [byte[]] $TlvMagic)) {
        throw "$path is not a BTstack TLV file (no 'BTstack' header)."
    }
    $pos = 8
    while ($pos + 8 -le $f.Length) {
        $tag = [uint32] (([uint32] $f[$pos] -shl 24) -bor ([uint32] $f[$pos + 1] -shl 16) -bor ([uint32] $f[$pos + 2] -shl 8) -bor [uint32] $f[$pos + 3])
        $len = [uint32] (([uint32] $f[$pos + 4] -shl 24) -bor ([uint32] $f[$pos + 5] -shl 16) -bor ([uint32] $f[$pos + 6] -shl 8) -bor [uint32] $f[$pos + 7])
        if ($len -gt $TlvMaxValue -or $pos + 8 + $len -gt $f.Length) {
            Write-Warning "$path has a damaged entry at offset $pos; ignoring the rest (BTstack does the same)."
            break
        }
        $entries.Remove($tag)
        if ($len -gt 0) { $entries[$tag] = [byte[]] $f[($pos + 8)..($pos + 7 + $len)] }
        $pos += 8 + $len
    }
    $entries
}

function Write-BtstackTlv([string] $path, $entries) {
    # Writes a compacted file (header + one entry per live tag), keeping a .bak of the old one.
    $ms = New-Object IO.MemoryStream
    $hdr = New-Object byte[] 8
    [Array]::Copy($TlvMagic, $hdr, $TlvMagic.Length)
    $ms.Write($hdr, 0, 8)
    foreach ($tag in $entries.Keys) {
        [byte[]] $v = $entries[$tag]
        [byte[]] $h = @(
            [byte](($tag -shr 24) -band 0xff), [byte](($tag -shr 16) -band 0xff), [byte](($tag -shr 8) -band 0xff), [byte]($tag -band 0xff),
            [byte](($v.Length -shr 24) -band 0xff), [byte](($v.Length -shr 16) -band 0xff), [byte](($v.Length -shr 8) -band 0xff), [byte]($v.Length -band 0xff))
        $ms.Write($h, 0, 8)
        $ms.Write($v, 0, $v.Length)
    }
    $tmp = "$path.new"
    [IO.File]::WriteAllBytes($tmp, $ms.ToArray())
    if (Test-Path -LiteralPath $path) { Copy-Item -LiteralPath $path -Destination "$path.bak" -Force }
    Move-Item -LiteralPath $tmp -Destination $path -Force
}

function Get-BtstackLinkKeys($entries) {
    # Returns one object per stored link key.
    foreach ($tag in @($entries.Keys)) {
        if (([uint32] $tag -shr 8) -ne ($BtlTagBase -shr 8)) { continue }
        [byte[]] $v = $entries[$tag]
        if ($v.Length -ne $LinkKeyEntry) {
            Write-Warning ("Link key tag BTL{0} is {1} bytes, expected {2}; skipped." -f ($tag -band 0xff), $v.Length, $LinkKeyEntry)
            continue
        }
        [pscustomobject] @{
            Tag   = [uint32] $tag
            Seq   = [BitConverter]::ToUInt32($v, 0)
            Addr  = [byte[]] $v[4..9]
            Key   = [byte[]] $v[10..25]
            Type  = [BitConverter]::ToUInt32($v, 28)
        }
    }
}

function Set-BtstackLinkKey($entries, [byte[]] $addr, [byte[]] $key, [uint32] $type, [int] $maxKeys = 16) {
    # Same slot choice as btstack_link_key_db_tlv_put_link_key: the headset's own slot, else an
    # empty one, else the least recently stored. seq_nr = highest + 1.
    $keys = @(Get-BtstackLinkKeys $entries)
    $mine = $keys | Where-Object { [Linq.Enumerable]::SequenceEqual($_.Addr, $addr) } | Select-Object -First 1
    $high = ($keys | Measure-Object -Property Seq -Maximum).Maximum
    if ($null -eq $high) { $high = 0 }
    if ($mine) { $tag = $mine.Tag }
    else {
        $tag = $null
        for ($i = 0; $i -lt $maxKeys; $i++) {
            if (-not $entries.Contains([uint32]($BtlTagBase -bor $i))) { $tag = [uint32]($BtlTagBase -bor $i); break }
        }
        if ($null -eq $tag) { $tag = ($keys | Sort-Object Seq | Select-Object -First 1).Tag }
    }
    $v = New-Object byte[] $LinkKeyEntry
    [Array]::Copy([BitConverter]::GetBytes([uint32]($high + 1)), 0, $v, 0, 4)
    [Array]::Copy($addr, 0, $v, 4, 6)
    [Array]::Copy($key, 0, $v, 10, 16)
    [Array]::Copy([BitConverter]::GetBytes([uint32] $type), 0, $v, 28, 4)
    $entries.Remove($tag)
    $entries[$tag] = $v
    $tag
}

# ---------------------------------------------------------------------------------------------
# Windows' key store: HKLM\SYSTEM\CurrentControlSet\Services\BTHPORT\Parameters\Keys\<adapter>,
# one REG_BINARY value per BR/EDR device, named by its address (lowercase hex, no colons),
# holding the 16-byte link key. Readable by SYSTEM only.

$RegNative = @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;

public static class LdacRegBackup {
    static readonly UIntPtr HKLM = new UIntPtr(0x80000002u);
    const int REG_OPTION_BACKUP_RESTORE = 4, KEY_READ = 0x20019, KEY_SET_VALUE = 0x2, REG_BINARY = 3;

    [StructLayout(LayoutKind.Sequential)] struct LUID { public uint Low; public int High; }
    [StructLayout(LayoutKind.Sequential)] struct TOKEN_PRIVILEGES { public int Count; public LUID Luid; public int Attributes; }

    [DllImport("advapi32.dll", SetLastError = true)] static extern bool OpenProcessToken(IntPtr h, int access, out IntPtr token);
    [DllImport("advapi32.dll", SetLastError = true, CharSet = CharSet.Unicode)] static extern bool LookupPrivilegeValue(string sys, string name, out LUID luid);
    [DllImport("advapi32.dll", SetLastError = true)] static extern bool AdjustTokenPrivileges(IntPtr token, bool disableAll, ref TOKEN_PRIVILEGES p, int len, IntPtr prev, IntPtr retLen);
    [DllImport("kernel32.dll")] static extern IntPtr GetCurrentProcess();
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
    [DllImport("advapi32.dll", CharSet = CharSet.Unicode)] static extern int RegOpenKeyEx(UIntPtr root, string sub, int options, int sam, out UIntPtr key);
    [DllImport("advapi32.dll", CharSet = CharSet.Unicode)] static extern int RegQueryValueEx(UIntPtr key, string name, IntPtr reserved, out int type, byte[] data, ref int len);
    [DllImport("advapi32.dll", CharSet = CharSet.Unicode)] static extern int RegSetValueEx(UIntPtr key, string name, int reserved, int type, byte[] data, int len);
    [DllImport("advapi32.dll", CharSet = CharSet.Unicode)] static extern int RegEnumValue(UIntPtr key, int index, System.Text.StringBuilder name, ref int nameLen, IntPtr reserved, out int type, IntPtr data, IntPtr dataLen);
    [DllImport("advapi32.dll")] static extern int RegCloseKey(UIntPtr key);

    public static void EnablePrivilege(string name) {
        IntPtr token;
        if (!OpenProcessToken(GetCurrentProcess(), 0x28 /* ADJUST_PRIVILEGES | QUERY */, out token)) throw new Win32Exception();
        try {
            TOKEN_PRIVILEGES tp = new TOKEN_PRIVILEGES();
            tp.Count = 1; tp.Attributes = 2; // SE_PRIVILEGE_ENABLED
            if (!LookupPrivilegeValue(null, name, out tp.Luid)) throw new Win32Exception();
            if (!AdjustTokenPrivileges(token, false, ref tp, 0, IntPtr.Zero, IntPtr.Zero)) throw new Win32Exception();
            int err = Marshal.GetLastWin32Error();
            if (err == 1300) throw new Exception(name + " is not held by this account; run elevated as an administrator.");
        } finally { CloseHandle(token); }
    }

    static UIntPtr Open(string sub, int sam) {
        UIntPtr key;
        int rc = RegOpenKeyEx(HKLM, sub, REG_OPTION_BACKUP_RESTORE, sam, out key);
        if (rc == 2) return UIntPtr.Zero;
        if (rc != 0) throw new Win32Exception(rc, "RegOpenKeyEx HKLM\\" + sub);
        return key;
    }

    // null if the key or value doesn't exist.
    public static byte[] ReadBinary(string sub, string name) {
        UIntPtr key = Open(sub, KEY_READ);
        if (key == UIntPtr.Zero) return null;
        try {
            int type, len = 0;
            int rc = RegQueryValueEx(key, name, IntPtr.Zero, out type, null, ref len);
            if (rc == 2) return null;
            if (rc != 0 && rc != 234) throw new Win32Exception(rc, "RegQueryValueEx " + name);
            byte[] data = new byte[len];
            rc = RegQueryValueEx(key, name, IntPtr.Zero, out type, data, ref len);
            if (rc != 0) throw new Win32Exception(rc, "RegQueryValueEx " + name);
            if (type != REG_BINARY) throw new Exception(name + " is not REG_BINARY (type " + type + ")");
            return data;
        } finally { RegCloseKey(key); }
    }

    public static void WriteBinary(string sub, string name, byte[] data) {
        UIntPtr key = Open(sub, KEY_SET_VALUE);
        if (key == UIntPtr.Zero) throw new Exception("HKLM\\" + sub + " doesn't exist");
        try {
            int rc = RegSetValueEx(key, name, 0, REG_BINARY, data, data.Length);
            if (rc != 0) throw new Win32Exception(rc, "RegSetValueEx " + name);
        } finally { RegCloseKey(key); }
    }

    // Value names under the key (no data), or null if the key doesn't exist.
    public static string[] ValueNames(string sub) {
        UIntPtr key = Open(sub, KEY_READ);
        if (key == UIntPtr.Zero) return null;
        try {
            var names = new System.Collections.Generic.List<string>();
            for (int i = 0; ; i++) {
                var sb = new System.Text.StringBuilder(256); int n = sb.Capacity, type;
                int rc = RegEnumValue(key, i, sb, ref n, IntPtr.Zero, out type, IntPtr.Zero, IntPtr.Zero);
                if (rc == 259) break;
                if (rc != 0) throw new Win32Exception(rc, "RegEnumValue");
                names.Add(sb.ToString());
            }
            return names.ToArray();
        } finally { RegCloseKey(key); }
    }
}
'@

function Initialize-RegBackup {
    if (-not ('LdacRegBackup' -as [type])) { Add-Type -TypeDefinition $RegNative }
    [LdacRegBackup]::EnablePrivilege('SeBackupPrivilege')
    [LdacRegBackup]::EnablePrivilege('SeRestorePrivilege')
}

function Get-WindowsKeysPath([byte[]] $adapter) { 'SYSTEM\CurrentControlSet\Services\BTHPORT\Parameters\Keys\' + (ConvertTo-HexText $adapter) }

function Get-WindowsLinkKey([byte[]] $adapter, [byte[]] $device) {
    $k = [LdacRegBackup]::ReadBinary((Get-WindowsKeysPath $adapter), (ConvertTo-HexText $device))
    if ($null -eq $k) { return $null }
    if ($k.Length -ne 16) { throw "Windows' key for $(ConvertTo-HexText $device ':') is $($k.Length) bytes, expected 16." }
    , $k
}

function Get-AdapterService {
    # 'BTHUSB' while Windows' stack owns the adapter, 'WinUSB' while LdacSource can use it.
    $d = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like 'USB\VID_*' -and $_.CompatibleID -contains 'USB\Class_E0&SubClass_01&Prot_01' -and $_.Service -in 'BTHUSB', 'WinUSB' } | Sort-Object { $_.Service -ne 'WinUSB' } | Select-Object -First 1
    if (-not $d) { return $null }
    (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_Service -ErrorAction SilentlyContinue).Data
}

$KeyTypeNames = @{
    0 = 'combination (legacy PIN)'; 3 = 'debug'; 4 = 'unauthenticated P-192'; 5 = 'authenticated P-192'
    6 = 'changed combination'; 7 = 'unauthenticated P-256'; 8 = 'authenticated P-256'
}

# ---------------------------------------------------------------------------------------------
# Main. Dot-sourcing the script ('. .\sync-link-key.ps1') only loads the functions above.

if ($MyInvocation.InvocationName -eq '.') { return }

$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) { throw 'Run this script from an elevated PowerShell (Run as administrator).' }

$outDir = Join-Path (Split-Path $PSScriptRoot -Parent) 'out'
if (-not $Device) {
    $ini = Join-Path $outDir 'LdacSource.ini'
    $line = if (Test-Path -LiteralPath $ini) { Select-String -LiteralPath $ini -Pattern '^Headset=(.+)$' | Select-Object -First 1 }
    if (-not $line) { throw "No headset chosen in ${ini}: pass -Device <address>." }
    $Device = $line.Matches[0].Groups[1].Value.Trim()
}
if (-not $Adapter) {
    $tlvs = @(Get-ChildItem -LiteralPath $outDir -Filter 'btstack_*.tlv' -ErrorAction SilentlyContinue)
    if ($tlvs.Count -ne 1) { throw "Can't tell the adapter from $outDir ($($tlvs.Count) btstack_*.tlv files): pass -Adapter <address>." }
    $Adapter = $tlvs[0].BaseName.Substring(8) -replace '-', ':'
}
[byte[]] $devAddr = ConvertTo-BdAddr $Device
[byte[]] $adAddr  = ConvertTo-BdAddr $Adapter
$devText = (ConvertTo-HexText $devAddr ':').ToUpperInvariant()
if (-not $Tlv) { $Tlv = Join-Path (Split-Path $PSScriptRoot -Parent) ("out\btstack_{0}.tlv" -f (ConvertTo-HexText $adAddr '-').ToUpperInvariant()) }

if (Get-Process LdacSource -ErrorAction SilentlyContinue) {
    if (-not $Show) { throw 'LdacSource is running. Close it (Ctrl+C) first: BTstack keeps the .tlv file open.' }
}

Initialize-RegBackup
[byte[]] $winKey = Get-WindowsLinkKey $adAddr $devAddr

$entries = $null
$btKey = $null
try {
    $entries = Read-BtstackTlv $Tlv
    $btKey = Get-BtstackLinkKeys $entries | Where-Object { [Linq.Enumerable]::SequenceEqual($_.Addr, $devAddr) } | Select-Object -First 1
} catch {
    if (-not $Show -or -not ($_.Exception -is [IO.IOException] -or $_.Exception.InnerException -is [IO.IOException])) { throw }
    Write-Warning "Can't read $Tlv (LdacSource has it open)."
}

function Show-State {
    $svc = Get-AdapterService
    Write-Host "Headset $devText, adapter $((ConvertTo-HexText $adAddr ':').ToUpperInvariant()), adapter driver: $(if ($svc) { $svc } else { 'not found' })"
    Write-Host ("  Windows : {0}" -f $(if ($winKey) { "key " + (Get-KeyFingerprint $winKey) } else { 'no key (never paired in Windows?)' }))
    if ($btKey) {
        Write-Host ("  BTstack : key {0}, type {1} ({2}), slot BTL{3}, seq {4}" -f (Get-KeyFingerprint $btKey.Key), $btKey.Type, $KeyTypeNames[[int] $btKey.Type], ($btKey.Tag -band 0xff), $btKey.Seq)
    } else {
        Write-Host "  BTstack : no key in $Tlv"
    }
    if ($winKey -and $btKey) {
        $same = [Linq.Enumerable]::SequenceEqual($winKey, $btKey.Key)
        $rev  = [Linq.Enumerable]::SequenceEqual($winKey, [byte[]] $btKey.Key[15..0])
        Write-Host ("  => {0}" -f $(if ($same) { 'same key: switching needs no pairing' } elseif ($rev) { 'same key, reversed byte order (use -ReverseKey)' } else { 'different keys: only the stack that paired last works without pairing' }))
    }
}

if ($Show) { Show-State; return }

if ($ToWindows) {
    if (-not $btKey) { throw "BTstack has no key for $devText in $Tlv. Pair with LdacSource first, or run without -ToWindows." }
    [byte[]] $k = $btKey.Key
    if ($ReverseKey) { $k = [byte[]] $k[15..0] }
    if (-not $winKey -and -not $Force) { throw "Windows has never paired $devText on this adapter; pair it in Windows once (or use -Force)." }
    if ($winKey -and [Linq.Enumerable]::SequenceEqual($winKey, $k)) { Write-Host 'Windows already has this key; nothing to do.'; Show-State; return }
    [LdacRegBackup]::WriteBinary((Get-WindowsKeysPath $adAddr), (ConvertTo-HexText $devAddr), $k)
    $winKey = Get-WindowsLinkKey $adAddr $devAddr
    Write-Host "Wrote BTstack's key for $devText into Windows' key store."
    if ((Get-AdapterService) -eq 'BTHUSB') {
        Write-Warning "Windows' Bluetooth stack is running and may still use the key it loaded. Disable and re-enable the adapter in Device Manager (or reboot) before connecting."
    }
    Show-State
    return
}

# Default: -ToBtstack
if (-not $winKey) { throw "Windows has no key for $devText on adapter $(ConvertTo-HexText $adAddr ':'). Pair the headset in Windows first." }
[byte[]] $k = $winKey
if ($ReverseKey) { $k = [byte[]] $k[15..0] }
if ($KeyType -eq 0) { $KeyType = if ($btKey -and $btKey.Type -in 4, 5, 7, 8) { [int] $btKey.Type } else { 4 } }
if ($btKey -and [Linq.Enumerable]::SequenceEqual($btKey.Key, $k) -and $btKey.Type -eq $KeyType) {
    Write-Host 'BTstack already has this key; nothing to do.'; Show-State; return
}
if (-not (Test-Path -LiteralPath (Split-Path $Tlv -Parent))) { throw "Folder for $Tlv doesn't exist." }
$tag = Set-BtstackLinkKey $entries $devAddr $k ([uint32] $KeyType)
Write-BtstackTlv $Tlv $entries
$btKey = Get-BtstackLinkKeys (Read-BtstackTlv $Tlv) | Where-Object { [Linq.Enumerable]::SequenceEqual($_.Addr, $devAddr) } | Select-Object -First 1
Write-Host ("Wrote Windows' key for {0} into {1} (slot BTL{2}, type {3}). Old file: {1}.bak" -f $devText, $Tlv, ($tag -band 0xff), $KeyType)
Show-State
