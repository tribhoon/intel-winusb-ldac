#Requires -RunAsAdministrator
<#
.SYNOPSIS
  Gives the Intel AX201 Bluetooth adapter to WinUSB, so LdacSource (BTstack) can drive it.
  Windows has no Bluetooth of its own until revert.ps1 runs.

.DESCRIPTION
  No driver binary of ours is involved: ax201_winusb.inf only binds Microsoft's winusb.sys, which
  loads with Secure Boot on. PnP still wants the INF in a signed catalog, so this script:

  1. Saves which INF Windows has on the adapter now (out\windows-bt-driver.txt), for revert.ps1.
  2. Builds out\winusb\ax201_winusb.cat with Inf2Cat (Windows Driver Kit).
  3. Signs it with this PC's local code-signing certificate: "CN=LdacA2dp Test Signing" if it's
     there, else "CN=LdacSource WinUSB (this PC)", which it creates once and trusts on this PC only
     (LocalMachine Root and TrustedPublisher). The key never leaves the machine store.
  4. Adds the package to the driver store and forces it onto the adapter.

  Tools: Inf2Cat.exe and signtool.exe are looked for under -ToolsRoot (default: the folder three
  levels up (the folder holding the repository), with the portable SDK/WDK under nuget). Without signtool it signs with
  PowerShell's Set-AuthenticodeSignature.
#>
param(
    [string] $ToolsRoot       # default: three levels up (the folder holding the repository)
)
. (Join-Path $PSScriptRoot 'common.ps1')
if (-not $ToolsRoot) { $ToolsRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path }

# 1. What Windows uses now (unless it's already ours).
$ours = @(Get-StoreDrivers | Where-Object Original -eq 'ax201_winusb.inf' | ForEach-Object Published)
$current = Get-Ax201DriverInf
New-Item -ItemType Directory -Force $OutDir | Out-Null
if ($current -and $ours -notcontains $current) {
    Set-Content -Path $SavedDriver -Value $current
    Write-Host "Windows' driver on the adapter: $current (saved for revert.ps1)"
}

# 2. The package, with a fresh catalog.
$pkg = Join-Path $OutDir 'winusb'
New-Item -ItemType Directory -Force $pkg | Out-Null
Copy-Item (Join-Path $PSScriptRoot 'ax201_winusb.inf') $pkg -Force
Remove-Item (Join-Path $pkg 'ax201_winusb.cat') -ErrorAction SilentlyContinue
$cat = Join-Path $pkg 'ax201_winusb.cat'
$inf2cat = Get-ChildItem (Join-Path $ToolsRoot 'nuget') -Recurse -Filter Inf2Cat.exe -ErrorAction SilentlyContinue |
           Select-Object -First 1
if ($inf2cat) {
    & $inf2cat.FullName /driver:$pkg /os:10_X64 /uselocaltime | Out-Host
    if ($LASTEXITCODE -or -not (Test-Path $cat)) { throw 'Inf2Cat failed' }
} elseif (Test-Path (Join-Path $PSScriptRoot 'ax201_winusb.cat')) {
    # The release zip's catalog (built by make-release.ps1, unsigned): signed below.
    Copy-Item (Join-Path $PSScriptRoot 'ax201_winusb.cat') $cat
} else {
    throw "Inf2Cat.exe (Windows Driver Kit) not found under $ToolsRoot\nuget, and no ax201_winusb.cat next to this script; pass -ToolsRoot"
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
pnputil /add-driver (Join-Path $pkg 'ax201_winusb.inf') | Out-Host
if ($LASTEXITCODE) { throw 'pnputil /add-driver failed' }
Install-ForcedDriver (Join-Path $pkg 'ax201_winusb.inf')
Show-Ax201
