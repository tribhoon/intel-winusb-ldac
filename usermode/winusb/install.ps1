<#
.SYNOPSIS
  Gives a USB Bluetooth adapter to WinUSB, so LdacSource (BTstack) can drive it.
  Windows has no Bluetooth of its own until revert.ps1 runs.

.DESCRIPTION
  Run it as administrator (-List works without). With one Intel adapter it takes that; with
  several, or another make, it asks which. -Adapter VID:PID chooses without asking.

  No driver binary of ours is involved: ax201_winusb.inf (Intel) only binds Microsoft's winusb.sys, which
  loads with Secure Boot on. PnP still wants the INF in a signed catalog, so this script:

  1. Saves which INF Windows has on the adapter now (out\windows-bt-driver.txt), for revert.ps1.
  2. Builds the package in out\winusb: ax201_winusb.inf for Intel's adapters, else
     ldacsource_winusb.inf, made from it with just the chosen adapter in it; and its catalog, with
     Inf2Cat (Windows Driver Kit), else the release zip's, else PowerShell's New-FileCatalog.
  3. Signs it with this PC's local code-signing certificate: "CN=LdacA2dp Test Signing" if it's
     there, else "CN=LdacSource WinUSB (this PC)", which it creates once and trusts on this PC only
     (LocalMachine Root and TrustedPublisher). The key never leaves the machine store.
  4. Adds the package to the driver store and forces it onto the adapter.

  Tools: Inf2Cat.exe and signtool.exe are looked for under -ToolsRoot (default: the folder three
  levels up (the folder holding the repository), with the portable SDK/WDK under nuget). Without signtool it signs with
  PowerShell's Set-AuthenticodeSignature.
#>
param(
    [string] $Adapter,        # USB ID of the adapter to take, like 8087:0026
    [switch] $List,           # only list the adapters
    [switch] $NoPrompt,       # never ask: without -Adapter, take an Intel one or fail (for scripts)
    [string] $ToolsRoot       # default: three levels up (the folder holding the repository)
)
. (Join-Path $PSScriptRoot 'common.ps1')
if (-not $ToolsRoot) { $ToolsRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path }

$adapters = @(Get-BluetoothAdapters)
if ($List) {
    $adapters | Format-Table Id, Name, Owner, @{ n = 'Needs'; e = { if ($_.Intel) { '' } else { 'untested: must work without a firmware download' } } } -AutoSize | Out-Host
    if (-not $adapters) { Write-Host 'No USB Bluetooth adapter found.' }
    return
}
if (-not ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Run this script from an elevated PowerShell (Run as administrator). -List works without.'
}
$a = Select-Adapter $adapters $Adapter -NoPrompt:$NoPrompt
$other = $adapters | Where-Object { $_.Owner -eq 'LdacSource' -and $_.InstanceId -ne $a.InstanceId } | Select-Object -First 1
if ($other) { throw "LdacSource has $($other.Name) ($($other.Id)) already: give that back first (revert.ps1)." }
if ($a.Owner -eq 'WinUSB') { Write-Host "$($a.Name) ($($a.Id)) is on WinUSB already (put there by hand), nothing to do."; return }
Write-Host "Adapter: $($a.Name) ($($a.Id))"

# 1. What Windows uses now (unless it's already ours).
New-Item -ItemType Directory -Force $OutDir | Out-Null
if ($a.Owner -eq 'Windows') {
    if ($a.Inf) {
        Set-Content -Path $SavedDriver -Value $a.Inf
        Write-Host "Windows' driver on the adapter: $($a.Inf) (saved for revert.ps1)"
    } else {
        Remove-Item $SavedDriver -ErrorAction SilentlyContinue      # not another adapter's
    }
}

# 2. The package, with a fresh catalog.
$base = if ($a.Listed) { 'ax201_winusb' } else { 'ldacsource_winusb' }
$pkg = Join-Path $OutDir 'winusb'
New-Item -ItemType Directory -Force $pkg | Out-Null
foreach ($f in $OurInfs) {
    Remove-Item (Join-Path $pkg $f), (Join-Path $pkg ($f -replace 'inf$', 'cat')) -ErrorAction SilentlyContinue
}
$inf = Join-Path $pkg "$base.inf"
$cat = Join-Path $pkg "$base.cat"
if ($a.Listed) {
    Copy-Item (Join-Path $PSScriptRoot 'ax201_winusb.inf') $inf
} else {
    New-AdapterInf (Join-Path $PSScriptRoot 'ax201_winusb.inf') $inf $a.Id
}
$inf2cat = Get-ChildItem (Join-Path $ToolsRoot 'nuget') -Recurse -Filter Inf2Cat.exe -ErrorAction SilentlyContinue |
           Select-Object -First 1
if ($inf2cat) {
    & $inf2cat.FullName /driver:$pkg /os:10_X64 /uselocaltime | Out-Host
    if ($LASTEXITCODE -or -not (Test-Path $cat)) { throw 'Inf2Cat failed' }
} elseif ($a.Listed -and (Test-Path (Join-Path $PSScriptRoot 'ax201_winusb.cat'))) {
    # The release zip's catalog (built by make-release.ps1, unsigned): signed below.
    Copy-Item (Join-Path $PSScriptRoot 'ax201_winusb.cat') $cat
} else {
    New-FileCatalog -Path $inf -CatalogFilePath $cat -CatalogVersion 2.0 | Out-Null
}

# 3. The local signing certificate.
$cert = Get-ChildItem Cert:\LocalMachine\My | Where-Object {
    $_.HasPrivateKey -and ($_.Subject -eq 'CN=LdacA2dp Test Signing' -or $_.Subject -eq 'CN=LdacSource WinUSB (this PC)')
} | Sort-Object NotAfter -Descending | Select-Object -First 1
if (-not $cert) {
    Write-Host 'Creating the local signing certificate "LdacSource WinUSB (this PC)"'
    $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject 'CN=LdacSource WinUSB (this PC)' `
        -CertStoreLocation Cert:\LocalMachine\My -KeyExportPolicy NonExportable -NotAfter (Get-Date).AddYears(10)
}
foreach ($storeName in 'Root', 'TrustedPublisher') {
    $store = New-Object Security.Cryptography.X509Certificates.X509Store($storeName, 'LocalMachine')
    $store.Open('ReadWrite')
    if (-not ($store.Certificates | Where-Object Thumbprint -eq $cert.Thumbprint)) {
        Write-Host "Trusting $($cert.Subject) in LocalMachine\$storeName"
        $store.Add([Security.Cryptography.X509Certificates.X509Certificate2]::new($cert.RawData))
    }
    $store.Close()
}

# 4. Sign, add, install.
$signtool = Get-ChildItem (Join-Path $ToolsRoot 'nuget') -Recurse -Filter signtool.exe -ErrorAction SilentlyContinue |
            Where-Object FullName -match '\\x64\\' | Select-Object -First 1
if ($signtool) {
    & $signtool.FullName sign /fd SHA256 /sm /s My /sha1 $cert.Thumbprint $cat | Out-Host
    if ($LASTEXITCODE) { throw 'signtool failed' }
} else {
    $r = Set-AuthenticodeSignature -FilePath $cat -Certificate $cert -HashAlgorithm SHA256
    if ($r.Status -ne 'Valid') { throw "signing the catalog failed: $($r.StatusMessage)" }
}
pnputil /add-driver $inf | Out-Host
if ($LASTEXITCODE) { throw 'pnputil /add-driver failed' }
Install-ForcedDriver $inf $a.InstanceId
Show-Adapter $a.InstanceId
