#Requires -RunAsAdministrator
<#
.SYNOPSIS
  Registers (or removes) the "LdacSource" scheduled task: LdacSourceTray.exe at logon, elevated.

.DESCRIPTION
  The task runs LdacSourceTray.exe when you log on, with highest privileges, so the tray can
  hand the Bluetooth adapter between Windows and LdacSource (a driver change) without a UAC
  prompt each time: at start it takes the adapter, and Quit gives it back to Windows.

  LdacSourceTray's "Start with Windows" menu item runs this elevated.

.EXAMPLE
  .\logon-task.ps1            # install (or update)
.EXAMPLE
  .\logon-task.ps1 -Remove
#>
param(
    [switch] $Remove,
    [string] $Exe = (Join-Path $PSScriptRoot '..\out\LdacSourceTray.exe'),
    [string] $User = "$env:USERDOMAIN\$env:USERNAME"
)
$ErrorActionPreference = 'Stop'
$name = 'LdacSource'

if ($Remove) {
    Unregister-ScheduledTask -TaskName $name -Confirm:$false -ErrorAction SilentlyContinue
    Write-Host "Removed the $name logon task."
    exit 0
}

$exe = (Resolve-Path $Exe).Path
$action = New-ScheduledTaskAction -Execute $exe -WorkingDirectory (Split-Path $exe)
$trigger = New-ScheduledTaskTrigger -AtLogOn -User $User
$principal = New-ScheduledTaskPrincipal -UserId $User -LogonType Interactive -RunLevel Highest
# No time limit, on battery too, one copy, normal priority (tasks default to 7: below normal).
$settings = New-ScheduledTaskSettingsSet -ExecutionTimeLimit ([TimeSpan]::Zero) -AllowStartIfOnBatteries `
    -DontStopIfGoingOnBatteries -MultipleInstances IgnoreNew -Priority 4 -StartWhenAvailable
Register-ScheduledTask -TaskName $name -Action $action -Trigger $trigger -Principal $principal -Settings $settings `
    -Description 'LdacSource tray: LDAC Bluetooth audio (BTstack over WinUSB). Runs elevated to switch the adapter driver.' `
    -Force | Out-Null

# The old per-user Run entry (earlier "Start with Windows") would start a second, unelevated copy.
Remove-ItemProperty -Path 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run' -Name $name -ErrorAction SilentlyContinue
Write-Host "Registered the $name logon task for $User -> $exe (elevated)."
