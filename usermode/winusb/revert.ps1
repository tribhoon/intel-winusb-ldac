#Requires -RunAsAdministrator
<#
.SYNOPSIS
  Gives the Bluetooth adapter back to Windows' own driver and removes the WinUSB
  package from the driver store.

.DESCRIPTION
  The INF put back is the one install.ps1 found on the adapter (out\windows-bt-driver.txt), or
  -Inf, or else the newest Intel ibtusb.inf in the driver store (other makes: Windows' own bth.inf).
  The adapter is the one LdacSource has, or -Adapter VID:PID (install.ps1 -List shows them).
#>
param(
    [string] $Inf,
    [string] $Adapter
)
. (Join-Path $PSScriptRoot 'common.ps1')

$adapters = @(Get-BluetoothAdapters)
$a = if ($Adapter) { Find-Adapter $adapters $Adapter } else {
    @($adapters | Where-Object Owner -eq 'LdacSource') + @($adapters | Where-Object Listed) | Select-Object -First 1
}
if (-not $a) { throw 'LdacSource has no Bluetooth adapter here. For one put on WinUSB by hand, pass -Adapter (install.ps1 -List).' }
Write-Host "Adapter: $($a.Name) ($($a.Id))"

if (-not $Inf -and (Test-Path $SavedDriver)) {
    $saved = (Get-Content $SavedDriver -Raw).Trim()
    $p = Join-Path $env:windir "INF\$saved"
    if ($saved -and (Test-Path $p)) { $Inf = $p } else { Write-Host "saved driver $saved is gone from the driver store" }
}
if (-not $Inf -and -not $a.Intel) { $Inf = Join-Path $env:windir 'INF\bth.inf' }
if (-not $Inf) {
    $best = Get-StoreDrivers | Where-Object Original -eq 'ibtusb.inf' | Sort-Object Version -Descending | Select-Object -First 1
    if (-not $best) { throw "Intel's Bluetooth driver (ibtusb.inf) isn't in the driver store; pass -Inf" }
    $Inf = Join-Path $env:windir "INF\$($best.Published)"
}
Write-Host "Putting back $Inf"
Install-ForcedDriver $Inf $a.InstanceId
foreach ($d in Get-StoreDrivers | Where-Object { $OurInfs -contains $_.Original }) {
    pnputil /delete-driver $d.Published | Out-Host
}
Show-Adapter $a.InstanceId
