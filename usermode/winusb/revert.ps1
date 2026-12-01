#Requires -RunAsAdministrator
<#
.SYNOPSIS
  Gives the Intel AX201 Bluetooth adapter back to Windows' own driver and removes the WinUSB
  package from the driver store.

.DESCRIPTION
  The INF put back is the one install.ps1 found on the adapter (out\windows-bt-driver.txt), or
  -Inf, or else the newest Intel ibtusb.inf in the driver store.
#>
param(
    [string] $Inf
)
. (Join-Path $PSScriptRoot 'common.ps1')

if (-not $Inf -and (Test-Path $SavedDriver)) {
    $saved = (Get-Content $SavedDriver -Raw).Trim()
    $p = Join-Path $env:windir "INF\$saved"
    if ($saved -and (Test-Path $p)) { $Inf = $p } else { Write-Host "saved driver $saved is gone from the driver store" }
}
if (-not $Inf) {
    $best = Get-StoreDrivers | Where-Object Original -eq 'ibtusb.inf' | Sort-Object Version -Descending | Select-Object -First 1
    if (-not $best) { throw "Intel's Bluetooth driver (ibtusb.inf) isn't in the driver store; pass -Inf" }
    $Inf = Join-Path $env:windir "INF\$($best.Published)"
}
Write-Host "Putting back $Inf"
Install-ForcedDriver $Inf
foreach ($d in Get-StoreDrivers | Where-Object Original -eq 'ax201_winusb.inf') {
    pnputil /delete-driver $d.Published | Out-Host
}
Show-Ax201
