# Shared by install.ps1 and revert.ps1: finding and choosing the adapter, forcing a driver onto it (what
# devcon "update" does: newdev.dll UpdateDriverForPlugAndPlayDevices), and where state goes.
$ErrorActionPreference = 'Stop'
# The adapters ax201_winusb.inf lists (Intel's: USB\VID_8087&PID_xxxx). For any other,
# install.ps1 writes ldacsource_winusb.inf with just that one in it.
$AdapterIds  = @(Get-Content (Join-Path $PSScriptRoot 'ax201_winusb.inf') |
    ForEach-Object { if ($_ -match 'USB\\(VID_\w{4}&PID_\w{4})\s*$') { $matches[1] } })
$OurInfs     = 'ax201_winusb.inf', 'ldacsource_winusb.inf'
$OutDir      = Join-Path $PSScriptRoot '..\out'
$SavedDriver = Join-Path $OutDir 'windows-bt-driver.txt'     # Windows' INF before the swap

if (-not ('LdacSource.NewDev' -as [type])) {
    Add-Type -Namespace LdacSource -Name NewDev -MemberDefinition @'
[DllImport("newdev.dll", CharSet = CharSet.Unicode, SetLastError = true)]
public static extern bool UpdateDriverForPlugAndPlayDevices(IntPtr hwnd, string hardwareId,
    string fullInfPath, uint installFlags, out bool rebootRequired);
'@
}

# Every USB Bluetooth adapter (class E0/01/01) that's a device of its own; BTstack can't open one
# function of a composite device. Owner: LdacSource (our INF), WinUSB (put there by hand), Windows.
function Get-BluetoothAdapters {
    $ours = @(Get-StoreDrivers | Where-Object { $OurInfs -contains $_.Original } | ForEach-Object Published)
    foreach ($d in Get-PnpDevice -PresentOnly) {
        if ($d.InstanceId -notmatch '^USB\\(VID_(\w{4})&PID_(\w{4}))\\') { continue }
        $listed = $AdapterIds -contains $matches[1]
        $id = '{0}:{1}' -f $matches[2], $matches[3]
        if (-not $listed -and $d.CompatibleID -notcontains 'USB\Class_E0&SubClass_01&Prot_01') { continue }
        $inf = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_DriverInfPath).Data
        [pscustomobject]@{
            Id         = $id.ToUpperInvariant()
            Name       = $d.FriendlyName
            Owner      = if ($inf -and $ours -contains $inf) { 'LdacSource' } elseif ($d.Service -eq 'WinUSB') { 'WinUSB' } else { 'Windows' }
            Intel      = $id -like '8087:*'
            Listed     = $listed
            Inf        = $inf
            InstanceId = $d.InstanceId
        }
    }
}

# The one in $Adapters with this "VID:PID".
function Find-Adapter([object[]]$Adapters, [string]$Id) {
    if ($Id -notmatch '^[0-9A-Fa-f]{4}:[0-9A-Fa-f]{4}$') { throw "-Adapter takes the USB ID, like 8087:0026 (see install.ps1 -List), not '$Id'." }
    $a = $Adapters | Where-Object Id -eq $Id | Select-Object -First 1
    if (-not $a) { throw "No Bluetooth adapter $Id is present (see install.ps1 -List)." }
    $a
}

# The adapter to give to LdacSource: -Adapter, else the only one, else ask. With -NoPrompt (the
# tray, no window to ask in) only an Intel one is taken without -Adapter.
function Select-Adapter([object[]]$Adapters, [string]$Id, [switch]$NoPrompt) {
    if (-not $Adapters) { throw 'No USB Bluetooth adapter found (one that is part of a composite USB device does not count).' }
    if ($Id) { return Find-Adapter $Adapters $Id }
    $has = @($Adapters | Where-Object Owner -eq 'LdacSource')
    if ($has) { return $has[0] }
    $intel = @($Adapters | Where-Object Intel)
    if ($NoPrompt) {
        if ($intel) { return $intel[0] }
        throw "No Intel adapter: choose one with -Adapter ($(@($Adapters | ForEach-Object Id) -join ', '))."
    }
    if ($Adapters.Count -eq 1 -and $intel) { return $intel[0] }
    Write-Host 'Bluetooth adapters:'
    for ($i = 0; $i -lt $Adapters.Count; $i++) {
        Write-Host ('  {0}. {1}  {2}  (driver: {3})' -f ($i + 1), $Adapters[$i].Id, $Adapters[$i].Name, $Adapters[$i].Owner)
    }
    Write-Host 'One that needs firmware from its Windows driver (most Realtek and MediaTek ones) will not work.'
    $n = 0
    $answer = Read-Host "Which one is for LdacSource? (1-$($Adapters.Count), Enter to cancel)"
    if (-not [int]::TryParse($answer, [ref]$n) -or $n -lt 1 -or $n -gt $Adapters.Count) { throw 'Cancelled, nothing changed.' }
    $Adapters[$n - 1]
}

# The device's hardware IDs, the most specific first (USB\VID_8087&PID_0026&REV_xxxx).
function Get-AdapterHardwareIds([string]$InstanceId) {
    (Get-PnpDeviceProperty -InstanceId $InstanceId -KeyName DEVPKEY_Device_HardwareIds).Data
}

# ax201_winusb.inf with this adapter ("VID:PID") in place of Intel's.
function New-AdapterInf([string]$Template, [string]$Path, [string]$Id) {
    $vid, $devPid = $Id -split ':'
    Get-Content $Template | Where-Object { $_ -notmatch '^\s*;|^%?Device0|&REV_' } | ForEach-Object {
        $_ -replace 'USB\\VID_\w{4}&PID_\w{4}', "USB\VID_$vid&PID_$devPid" `
           -replace 'ax201_winusb', 'ldacsource_winusb' `
           -replace '"Intel AX201 Bluetooth', "`"Bluetooth adapter $Id"
    } | Set-Content $Path -Encoding ASCII
}

function Install-ForcedDriver([string]$Inf, [string]$InstanceId) {
    $reboot = $false
    foreach ($id in Get-AdapterHardwareIds $InstanceId) {
        $ok = [LdacSource.NewDev]::UpdateDriverForPlugAndPlayDevices([IntPtr]::Zero, $id, $Inf, 1, [ref]$reboot)  # 1 = INSTALLFLAG_FORCE
        if ($ok) { break }
        $err = [Runtime.InteropServices.Marshal]::GetLastWin32Error()     # the INF may list only a less specific one
    }
    if (-not $ok) { throw "UpdateDriverForPlugAndPlayDevices($id, $Inf) failed, error $err" }
    if ($reboot) { Write-Host 'Windows asks for a reboot to finish.' }
}

# Driver store packages: published name, original name, provider, version.
function Get-StoreDrivers {
    $out = pnputil /enum-drivers | Out-String
    foreach ($b in ($out -split '\r?\n\s*\r?\n')) {
        if ($b -match 'Published Name:\s+(\S+)' ) {
            $pub = $matches[1]
            [pscustomobject]@{
                Published = $pub
                Original  = if ($b -match 'Original Name:\s+(\S+)') { $matches[1] } else { '' }
                Provider  = if ($b -match 'Provider Name:\s+(.+)')  { $matches[1].Trim() } else { '' }
                Version   = if ($b -match 'Driver Version:\s+\S+\s+(\S+)') { [version]$matches[1] } else { [version]'0.0' }
            }
        }
    }
}

# After a driver swap the adapter re-enumerates for a few seconds: wait for it, never throw.
function Show-Adapter([string]$InstanceId) {
    for ($i = 0; $i -lt 20; $i++) {
        try {
            $x = Get-PnpDevice -InstanceId $InstanceId
            $svc = (Get-PnpDeviceProperty -InstanceId $x.InstanceId -KeyName DEVPKEY_Device_Service).Data
            Write-Host ("{0}  [{1}]  service={2}  inf={3}  status={4}" -f $x.FriendlyName, $x.Class, $svc,
                        (Get-PnpDeviceProperty -InstanceId $InstanceId -KeyName DEVPKEY_Device_DriverInfPath).Data, $x.Status)
            return
        } catch {
            Start-Sleep -Milliseconds 500
        }
    }
    Write-Host 'The adapter has not come back yet (it may still be re-enumerating).'
}
