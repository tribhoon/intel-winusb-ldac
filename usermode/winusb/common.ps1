# Shared by install.ps1 and revert.ps1: the AX201's device node, forcing a driver onto it (what
# devcon "update" does: newdev.dll UpdateDriverForPlugAndPlayDevices), and where state goes.
$ErrorActionPreference = 'Stop'
$Ax201VidPid = 'VID_8087&PID_0026'
$OutDir      = Join-Path $PSScriptRoot '..\out'
$SavedDriver = Join-Path $OutDir 'windows-bt-driver.txt'     # Windows' INF before the swap

if (-not ('Ax201.NewDev' -as [type])) {
    Add-Type -Namespace Ax201 -Name NewDev -MemberDefinition @'
[DllImport("newdev.dll", CharSet = CharSet.Unicode, SetLastError = true)]
public static extern bool UpdateDriverForPlugAndPlayDevices(IntPtr hwnd, string hardwareId,
    string fullInfPath, uint installFlags, out bool rebootRequired);
'@
}

function Get-Ax201 {
    $d = Get-PnpDevice -PresentOnly | Where-Object InstanceId -like "USB\$Ax201VidPid\*" | Select-Object -First 1
    if (-not $d) { throw "No Intel AX201 Bluetooth adapter (USB $Ax201VidPid) is present." }
    $d
}

# The device's most specific hardware ID (USB\VID_8087&PID_0026&REV_xxxx).
function Get-Ax201HardwareId {
    $ids = (Get-PnpDeviceProperty -InstanceId (Get-Ax201).InstanceId -KeyName DEVPKEY_Device_HardwareIds).Data
    $ids | Select-Object -First 1
}

function Get-Ax201DriverInf {
    (Get-PnpDeviceProperty -InstanceId (Get-Ax201).InstanceId -KeyName DEVPKEY_Device_DriverInfPath).Data
}

function Install-ForcedDriver([string]$Inf) {
    $id = Get-Ax201HardwareId
    $reboot = $false
    $ok = [Ax201.NewDev]::UpdateDriverForPlugAndPlayDevices([IntPtr]::Zero, $id, $Inf, 1, [ref]$reboot)  # 1 = INSTALLFLAG_FORCE
    if (-not $ok) {
        throw ("UpdateDriverForPlugAndPlayDevices({0}, {1}) failed, error {2}" -f $id, $Inf,
               [Runtime.InteropServices.Marshal]::GetLastWin32Error())
    }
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
function Show-Ax201 {
    for ($i = 0; $i -lt 20; $i++) {
        try {
            $x = Get-Ax201
            $svc = (Get-PnpDeviceProperty -InstanceId $x.InstanceId -KeyName DEVPKEY_Device_Service).Data
            Write-Host ("{0}  [{1}]  service={2}  inf={3}  status={4}" -f $x.FriendlyName, $x.Class, $svc,
                        (Get-Ax201DriverInf), $x.Status)
            return
        } catch {
            Start-Sleep -Milliseconds 500
        }
    }
    Write-Host 'The adapter has not come back yet (it may still be re-enumerating).'
}
