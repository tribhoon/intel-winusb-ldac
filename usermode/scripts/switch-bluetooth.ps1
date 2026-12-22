#Requires -RunAsAdministrator
<#
.SYNOPSIS
  Hands the Bluetooth adapter to LdacSource (WinUSB) or back to Windows, with the
  headset's link key copied along so neither side needs to pair again.

.DESCRIPTION
  -To LdacSource   sync-link-key.ps1 (Windows' key into BTstack's .tlv), then install.ps1
  -To Windows      sync-link-key.ps1 -ToWindows (BTstack's key into the registry), then revert.ps1

  LdacSourceTray runs this elevated from its menu. LdacSource must not be running (BTstack keeps
  its .tlv open). A failed key copy is logged and doesn't stop the switch: the headset then
  pairs again on the other side.

  Output goes to usermode\out\switch-bluetooth.log.
#>
param(
    [Parameter(Mandatory)] [ValidateSet('LdacSource', 'Windows')] [string] $To,
    [string] $Adapter,        # its USB ID, like 8087:0026 (default: LdacSource's, else an Intel one)
    [string] $WinUsbDir       # default: ..\winusb (Windows PowerShell 5.1 has no $PSScriptRoot in param defaults here)
)
$ErrorActionPreference = 'Stop'
if (-not $WinUsbDir) { $WinUsbDir = Join-Path $PSScriptRoot '..\winusb' }
$log = Join-Path $PSScriptRoot '..\out\switch-bluetooth.log'
# A transcript that can't start (file in use) mustn't stop the switch; say why in a side file.
try {
    Start-Transcript -Path $log -Append | Out-Null
} catch {
    Add-Content -Path (Join-Path $PSScriptRoot '..\out\switch-bluetooth.err') -Value "$(Get-Date -Format s) transcript: $_"
}
$code = 0
try {
    $sync = Join-Path $PSScriptRoot 'sync-link-key.ps1'
    if ($To -eq 'LdacSource') {
        try { & $sync } catch { Write-Warning "link key not copied to LdacSource: $_" }
        & (Join-Path $WinUsbDir 'install.ps1') -Adapter $Adapter -NoPrompt
    } else {
        try { & $sync -ToWindows } catch { Write-Warning "link key not copied to Windows: $_" }
        & (Join-Path $WinUsbDir 'revert.ps1') -Adapter $Adapter
    }
    Write-Host "Bluetooth adapter handed to $To."
} catch {
    Write-Host "switch to $To failed: $_"
    $code = 1
} finally {
    Stop-Transcript | Out-Null
}
exit $code
