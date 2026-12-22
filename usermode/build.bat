@echo off
rem Builds LdacSource.exe: the user-mode LDAC A2DP source (BTstack over the
rem PC's Bluetooth adapter on WinUSB). No CMake. Run from PowerShell:
rem   cmd /c usermode\build.bat          (app only, reuses btstack.lib)
rem   cmd /c usermode\build.bat full     (rebuild BTstack too)
rem   cmd /c usermode\build.bat prof     (with the sampling profiler: out\profile.txt)
rem   cmd /c usermode\build.bat test     (simulations only: Adaptive bitrate, Intel firmware loading)
rem Where things are (environment variables, each optional):
rem   compiler  cl on PATH (a Visual Studio "x64 Native Tools" prompt), else the
rem             portable MSVC + Windows SDK under TOOLS
rem   TOOLS     default: the folder that holds this repository
rem   BTSTACK   BTstack's source, default: btstack next to this repository
rem   FIRMWARE  Intel ibt-*.sfi/.ddc files, default: the repository's firmware\intel
setlocal enabledelayedexpansion
set U=%~dp0
set U=%U:~0,-1%
for %%P in ("%U%\..\..") do set PARENT=%%~fP
if not defined TOOLS set TOOLS=%PARENT%
if not defined BTSTACK set BTSTACK=%PARENT%\btstack
if not defined FIRMWARE for %%F in ("%U%\..\firmware\intel") do set FIRMWARE=%%~fF
if not exist "%BTSTACK%\src\btstack.h" (echo BTstack not found in %BTSTACK%: set BTSTACK & exit /b 1)

set RC=rc
where cl >nul 2>nul && goto tools_done
set R=%TOOLS%
set MSVC=%R%\VC\Tools\MSVC\14.44.35207
set SDKH=%R%\nuget\Microsoft.Windows.SDK.CPP.10.0.28000.1721\c\Include\10.0.28000.0
set SDKL=%R%\nuget\Microsoft.Windows.SDK.CPP.x64.10.0.28000.1721\c
if not exist "%MSVC%\bin\Hostx64\x64\cl.exe" (echo No cl on PATH and no portable toolchain in %TOOLS%: use an x64 Native Tools prompt & exit /b 1)
set INCLUDE=%MSVC%\include;%SDKH%\ucrt;%SDKH%\shared;%SDKH%\um
set LIB=%MSVC%\lib\x64;%SDKL%\ucrt\x64;%SDKL%\um\x64
set PATH=%MSVC%\bin\Hostx64\x64;%PATH%
set RC="%R%\nuget\Microsoft.Windows.SDK.CPP.10.0.28000.1721\c\bin\10.0.28000.0\x64\rc.exe"
:tools_done

set B=%BTSTACK%
set LDAC=%U%\..\third_party\libldac
set OUT=%U%\out
set OBJ=%OUT%\obj
set BOBJ=%OUT%\obj-btstack
if not exist "%OBJ%" mkdir "%OBJ%"
if not exist "%BOBJ%" mkdir "%BOBJ%"

rem Our btstack_config.h comes first, so BTstack and the app agree on it.
set INC=/I"%U%" /I"%B%\src" /I"%B%\chipset\intel" /I"%B%\platform\embedded" /I"%B%\platform\posix" ^
 /I"%B%\platform\windows" /I"%B%\3rd-party\bluedroid\decoder\include" /I"%B%\3rd-party\bluedroid\encoder\include" ^
 /I"%B%\3rd-party\micro-ecc" /I"%B%\3rd-party\md5" /I"%B%\3rd-party\rijndael" /I"%B%\3rd-party\yxml" ^
 /I"%B%\3rd-party\lc3-google\include"
set CF=/nologo /c /O2 /W1 /MT /Zi /D_CRT_SECURE_NO_WARNINGS /DWIN32_LEAN_AND_MEAN /utf-8 %INC%

if /i "%1"=="full" del /q "%OUT%\btstack.lib" 2>nul
set PROF=
if /i "%1"=="prof" set PROF=/DLDAC_PROFILE
if /i "%1"=="test" goto app
if exist "%OUT%\btstack.lib" goto app

rem --- BTstack library (same source globs as the proven test build, minus mesh/modplayer/demo code).
set RSP=%OUT%\btstack.rsp
> "%RSP%" echo %CF% /Fd"%BOBJ%\btstack.pdb"
for %%D in (src src\classic src\ble src\ble\gatt-service platform\windows chipset\intel ^
            3rd-party\bluedroid\encoder\srce 3rd-party\bluedroid\decoder\srce) do (
  for %%F in ("%B%\%%D\*.c") do if /i not "%%~nF"=="le_device_db_memory" >> "%RSP%" echo "%%F"
)
for %%F in ("%B%\3rd-party\micro-ecc\uECC.c" "%B%\3rd-party\md5\md5.c" "%B%\3rd-party\rijndael\rijndael.c" ^
 "%B%\3rd-party\yxml\yxml.c") do >> "%RSP%" echo "%%~F"
del /q "%BOBJ%\*.obj" 2>nul
pushd "%BOBJ%"
cl @"%RSP%" > "%OUT%\btstack-build.log" 2>&1 || (type "%OUT%\btstack-build.log" & popd & exit /b 1)
lib /nologo /out:"%OUT%\btstack.lib" *.obj || (popd & exit /b 1)
popd
echo BTstack library built.

:app
rem --- libldac (Sony, Apache-2.0), float build for user mode.
set LF=/nologo /c /O2 /W1 /MT /Zi /D_CRT_SECURE_NO_WARNINGS /FI"%U%\compat\ldac_compat.h" /I"%U%\compat" ^
 /I"%LDAC%\inc" /I"%LDAC%\src" /I"%LDAC%\abr\inc" /Fd"%OBJ%\app.pdb" /Fo"%OBJ%\\"
cl %LF% "%LDAC%\src\ldaclib.c" "%LDAC%\src\ldacBT.c" "%LDAC%\abr\src\ldacBT_abr.c" || exit /b 1
if /i not "%1"=="test" goto notest
cl /nologo /O2 /W3 /MT /D_CRT_SECURE_NO_WARNINGS /I"%LDAC%\inc" /I"%LDAC%\abr\inc" /Fo"%OBJ%\\" /Fe"%OUT%\abr_sim.exe" ^
 "%U%\tests\abr_sim.c" "%U%\abr.c" "%OBJ%\ldaclib.obj" "%OBJ%\ldacBT.obj" "%OBJ%\ldacBT_abr.obj" || exit /b 1
"%OUT%\abr_sim.exe" %2 || exit /b 1
cl /nologo /O2 /W3 /MT /D_CRT_SECURE_NO_WARNINGS /Fo"%OBJ%\\" /Fe"%OUT%\stretch_sim.exe" ^
 "%U%\tests\stretch_sim.c" "%U%\stretch.c" || exit /b 1
"%OUT%\stretch_sim.exe" || exit /b 1
if not exist "%OUT%\btstack.lib" (echo No btstack.lib yet: firmware loader not tested & exit /b 0)
if not exist "%OBJ%\fwtest" mkdir "%OBJ%\fwtest"
cl %CF% /Fo"%OBJ%\fwtest\\" /Fd"%OBJ%\fwtest\t.pdb" "%U%\tests\intel_fw_sim.c" "%U%\intel_fw.c" || exit /b 1
link /nologo /OUT:"%OUT%\intel_fw_sim.exe" "%OBJ%\fwtest\intel_fw_sim.obj" "%OBJ%\fwtest\intel_fw.obj" "%OUT%\btstack.lib" ^
 setupapi.lib winusb.lib advapi32.lib user32.lib || exit /b 1
"%OUT%\intel_fw_sim.exe" "%FIRMWARE%" "%OBJ%\fwtest"
exit /b
:notest

rem --- The app.
set AF=/nologo /c /O2 /W3 /MT /Zi /D_CRT_SECURE_NO_WARNINGS /DWIN32_LEAN_AND_MEAN /utf-8 %INC% ^
 /I"%LDAC%\inc" /I"%LDAC%\abr\inc" /Fd"%OBJ%\app.pdb" /Fo"%OBJ%\\" %PROF%
cl %AF% "%U%\main.c" "%U%\log.c" "%U%\fifo.c" "%U%\source.c" "%U%\avrcp_vol.c" "%U%\status.c" ^
 "%U%\devices.c" "%U%\hfp_link.c" "%U%\fastpair.c" "%U%\intel_fw.c" "%U%\adapter.c" "%U%\abr.c" "%U%\stretch.c" "%U%\prof.c" || exit /b 1
cl %AF% /EHsc "%U%\capture.cpp" "%U%\aac.cpp" || exit /b 1
rem The tray app: main.c again without its console main(), plus the UI.
cl %AF% /DLDAC_TRAY /Fo"%OBJ%\main_tray.obj" "%U%\main.c" || exit /b 1
cl %AF% /EHsc "%U%\tray.cpp" || exit /b 1
rem Icon + version information (res\LdacSource.rc, version.h).
%RC% /nologo /fo "%OBJ%\LdacSource.res" "%U%\res\LdacSource.rc" || exit /b 1
%RC% /nologo /d TRAY /fo "%OBJ%\LdacSourceTray.res" "%U%\res\LdacSource.rc" || exit /b 1

set ENGINE="%OBJ%\log.obj" "%OBJ%\fifo.obj" "%OBJ%\source.obj" "%OBJ%\avrcp_vol.obj" "%OBJ%\capture.obj" "%OBJ%\aac.obj" ^
 "%OBJ%\status.obj" "%OBJ%\devices.obj" "%OBJ%\hfp_link.obj" "%OBJ%\fastpair.obj" "%OBJ%\intel_fw.obj" "%OBJ%\adapter.obj" "%OBJ%\abr.obj" "%OBJ%\stretch.obj" "%OBJ%\prof.obj" "%OBJ%\ldaclib.obj" "%OBJ%\ldacBT.obj" "%OBJ%\ldacBT_abr.obj" "%OUT%\btstack.lib" ^
 setupapi.lib winusb.lib advapi32.lib user32.lib ole32.lib avrt.lib winmm.lib uuid.lib ^
 mfplat.lib mfuuid.lib wmcodecdspuuid.lib dbghelp.lib

rem Either exe may be running (and so locked): each link only fails on its own.
set FAIL=
link /nologo /DEBUG /OPT:REF /OPT:ICF /SUBSYSTEM:CONSOLE /OUT:"%OUT%\LdacSource.exe" /PDB:"%OUT%\LdacSource.pdb" ^
 "%OBJ%\main.obj" "%OBJ%\LdacSource.res" %ENGINE% || set FAIL=1
link /nologo /DEBUG /OPT:REF /OPT:ICF /SUBSYSTEM:WINDOWS /OUT:"%OUT%\LdacSourceTray.exe" /PDB:"%OUT%\LdacSourceTray.pdb" ^
 "%OBJ%\main_tray.obj" "%OBJ%\tray.obj" "%OBJ%\LdacSourceTray.res" %ENGINE% gdi32.lib gdiplus.lib shell32.lib dwmapi.lib shcore.lib || set FAIL=1
if defined FAIL exit /b 1

rem Intel firmware, only used if the controller comes up in its bootloader
rem (after a cold boot): from linux-firmware, see README.
if exist "%FIRMWARE%\*.sfi" copy /y "%FIRMWARE%\*.sfi" "%OUT%\" >nul
if exist "%FIRMWARE%\*.ddc" copy /y "%FIRMWARE%\*.ddc" "%OUT%\" >nul
if not exist "%OUT%\*.sfi" echo Note: no Intel firmware in %FIRMWARE% (see README: needed after a cold boot)
echo Built: %OUT%\LdacSource.exe, %OUT%\LdacSourceTray.exe
