<#
.SYNOPSIS
  Packs LdacSource into out\release\LdacSource-<version>.zip (version from version.h).

.DESCRIPTION
  Build first (build.bat). The zip keeps the repo's layout, which the exes and scripts rely on:

    LdacSource-<version>\
      out\       LdacSourceTray.exe, LdacSource.exe, Intel firmware (.sfi/.ddc)
      scripts\   switch-bluetooth.ps1, logon-task.ps1, sync-link-key.ps1
      winusb\    ax201_winusb.inf, an unsigned ax201_winusb.cat, install/revert scripts
      LICENSES\  LdacSource (MIT), BTstack, libldac (Apache-2.0 + NOTICE), Intel firmware
      README.md, THIRD-PARTY.txt

  Left out on purpose: link keys (btstack_*.tlv), LdacSource.ini, logs, packet logs, .pdb.
  The catalog is built here with Inf2Cat, unsigned: winusb\install.ps1 signs it on the PC it
  installs on, with that PC's own certificate.
#>
param(
    [string] $ToolsRoot,      # default: three levels up (the folder holding the repository)
    [string] $Btstack         # BTstack's source (for its LICENSE): default $env:BTSTACK, else btstack in $ToolsRoot
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent                         # usermode
if (-not $ToolsRoot) { $ToolsRoot = (Resolve-Path (Join-Path $root '..\..')).Path }
$ver = ([regex]::Match((Get-Content (Join-Path $root 'version.h') -Raw), '#define LDAC_VERSION\s+"([^"]+)"')).Groups[1].Value
if (-not $ver) { throw 'LDAC_VERSION not found in version.h' }
$name = "LdacSource-$ver"
$rel = Join-Path $root "out\release"
$stage = Join-Path $rel $name
if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
New-Item -ItemType Directory -Force "$stage\out", "$stage\scripts", "$stage\winusb", "$stage\LICENSES" | Out-Null

$out = Join-Path $root 'out'
foreach ($f in 'LdacSourceTray.exe', 'LdacSource.exe') {
    if (-not (Test-Path "$out\$f")) { throw "$f not built: run build.bat first" }
    Copy-Item "$out\$f" "$stage\out"
}
Copy-Item "$out\*.sfi", "$out\*.ddc" "$stage\out"
Copy-Item (Join-Path $root 'scripts\switch-bluetooth.ps1'), (Join-Path $root 'scripts\logon-task.ps1'),
          (Join-Path $root 'scripts\sync-link-key.ps1') "$stage\scripts"
Copy-Item (Join-Path $root 'winusb\*') "$stage\winusb" -Exclude '*.cat'
Copy-Item (Join-Path $root 'README.md') $stage

# Licences: a binary release must carry BTstack's and Intel's notices, and libldac's licence and
# NOTICE (Apache-2.0, section 4).
if (-not $Btstack) { $Btstack = if ($env:BTSTACK) { $env:BTSTACK } else { Join-Path $ToolsRoot 'btstack' } }
$repo = Split-Path $root -Parent
$licences = [ordered]@{
    'LdacSource-MIT.txt'             = Join-Path $repo 'LICENSE'
    'BTstack-LICENSE.txt'            = Join-Path $Btstack 'LICENSE'
    'libldac-LICENSE.txt'            = Join-Path $repo 'third_party\libldac\LICENSE'
    'libldac-NOTICE.txt'             = Join-Path $repo 'third_party\libldac\NOTICE'
    'Intel-LICENCE.ibt_firmware.txt' = Join-Path $repo 'firmware\LICENCE.ibt_firmware'
}
foreach ($l in $licences.GetEnumerator()) {
    if (-not (Test-Path $l.Value)) { throw "licence file missing: $($l.Value)" }
    Copy-Item $l.Value (Join-Path "$stage\LICENSES" $l.Key)
}

$inf2cat = Get-ChildItem (Join-Path $ToolsRoot 'nuget') -Recurse -Filter Inf2Cat.exe -ErrorAction SilentlyContinue |
           Select-Object -First 1
if (-not $inf2cat) { throw "Inf2Cat.exe not found under $ToolsRoot\nuget" }
& $inf2cat.FullName /driver:"$stage\winusb" /os:10_X64 /uselocaltime | Out-Null
if ($LASTEXITCODE -or -not (Test-Path "$stage\winusb\ax201_winusb.cat")) { throw 'Inf2Cat failed' }

@"
LdacSource $ver

LdacSource's own code is under the MIT license (LICENSES\LdacSource-MIT.txt). The program also
contains, each under its own licence in LICENSES\:

- BTstack, (C) BlueKitchen GmbH (BTstack-LICENSE.txt): free for personal, non-commercial use
  only (its clause 4), so LdacSource as a whole is too. Commercial use needs a licence from
  BlueKitchen.
- libldac, (C) Sony Corporation (libldac-LICENSE.txt, Apache-2.0, and libldac-NOTICE.txt).
- The .sfi/.ddc files in out\ are Intel's Bluetooth controller firmware (ibt-*), unmodified, as
  Intel distributes them in linux-firmware (Intel-LICENCE.ibt_firmware.txt). LdacSource loads
  them only if the AX201 comes up in its bootloader. Intel doesn't endorse this project.

LDAC is a trademark of Sony Corporation. This project isn't affiliated with or endorsed by Sony,
Intel, Google, realme or BlueKitchen.
"@ | Set-Content "$stage\THIRD-PARTY.txt"

$zip = Join-Path $rel "$name.zip"
if (Test-Path $zip) { Remove-Item $zip }
Compress-Archive -Path $stage -DestinationPath $zip
Write-Host "Wrote $zip"
Get-ChildItem $stage -Recurse -File | ForEach-Object { $_.FullName.Substring($rel.Length + 1) }
