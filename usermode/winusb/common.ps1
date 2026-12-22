# Shared by install.ps1 and revert.ps1: the adapter's device node, forcing a driver onto it (what
# devcon "update" does: newdev.dll UpdateDriverForPlugAndPlayDevices), and where state goes.
$ErrorActionPreference = 'Stop'
# The adapters the INF lists (USB\VID_8087&PID_xxxx).
$AdapterIds  = @(Get-Content (Join-Path $PSScriptRoot 'ax201_winusb.inf') |
    ForEach-Object { if ($_ -match 'USB\\(VID_\w{4}&PID_\w{4})\s*$') { $matches[1] } })
$OutDir      = Join-Path $PSScriptRoot '..\out'
$SavedDriver = Join-Path $OutDir 'windows-bt-driver.txt'     # Windows' INF before the swap

if (-not ('LdacSource.NewDev' -as [type])) {
    Add-Type -Namespace LdacSource -Name NewDev -MemberDefinition @'
[DllImport("newdev.dll", CharSet = CharSet.Unicode, SetLastError = true)]
public static extern bool UpdateDriverForPlugAndPlayDevices(IntPtr hwnd, string hardwareId,
    string fullInfPath, uint installFlags, out bool rebootRequired);
'@
}

function Get-Adapter {
    $d = Get-PnpDevice -PresentOnly | Where-Object {
        $_.InstanceId -match '^USB\\(VID_\w{4}&PID_\w{4})\\' -and $AdapterIds -contains $matches[1]
    } | Select-Object -First 1
    if (-not $d) { throw 'No Intel Bluetooth adapter that ax201_winusb.inf lists is present.' }
    $d
}

# The device's hardware IDs, the most specific first (USB\VID_8087&PID_0026&REV_xxxx).
function Get-AdapterHardwareIds {
    (Get-PnpDeviceProperty -InstanceId (Get-Adapter).InstanceId -KeyName DEVPKEY_Device_HardwareIds).Data
}

function Get-AdapterDriverInf {
    (Get-PnpDeviceProperty -InstanceId (Get-Adapter).InstanceId -KeyName DEVPKEY_Device_DriverInfPath).Data
}

function Install-ForcedDriver([string]$Inf) {
    $reboot = $false
    foreach ($id in Get-AdapterHardwareIds) {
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
function Show-Adapter {
    for ($i = 0; $i -lt 20; $i++) {
        try {
            $x = Get-Adapter
            $svc = (Get-PnpDeviceProperty -InstanceId $x.InstanceId -KeyName DEVPKEY_Device_Service).Data
            Write-Host ("{0}  [{1}]  service={2}  inf={3}  status={4}" -f $x.FriendlyName, $x.Class, $svc,
                        (Get-AdapterDriverInf), $x.Status)
            return
        } catch {
            Start-Sleep -Milliseconds 500
        }
    }
    Write-Host 'The adapter has not come back yet (it may still be re-enumerating).'
}
