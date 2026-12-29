@echo off
setlocal
where cl.exe >nul 2>nul
if not errorlevel 1 goto :have_cl

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo [ERROR] Visual Studio Installer ^(vswhere.exe^) not found.
    exit /b 1
)
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSINSTALL=%%i"
if not defined VSINSTALL (
    echo [ERROR] Could not locate MSVC x64 BuildTools installation.
    exit /b 1
)
call "%VSINSTALL%\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 (
    echo [ERROR] Could not initialize MSVC x64 BuildTools.
    exit /b 1
)

:have_cl

cd /d "%~dp0"
if not exist "native\obj" mkdir "native\obj"

echo [1/2] Compiling resources...
rc.exe /nologo /fo "native\obj\resource.res" "native\resource.rc"
if errorlevel 1 exit /b 1

echo [2/2] Compiling BatteryTray.exe (Release, C++20, size and memory optimized)...
cl.exe /nologo /W4 /utf-8 /std:c++20 /EHsc /O1 /Os /GL /Gy /Gw /DNDEBUG /DNOMINMAX /DUNICODE /D_UNICODE /MT ^
    /Fo"native\obj\\" ^
    "native\main.cpp" ^
    "native\state.cpp" ^
    "native\oppo_bt.cpp" ^
    "native\providers\bluetooth_universal_provider.cpp" ^
    "native\providers\compx_hid_provider.cpp" ^
    "native\providers\logitech_hidpp_provider.cpp" ^
    "native\providers\gamepad_provider.cpp" ^
    "native\providers\system_battery_provider.cpp" ^
    "native\providers\advanced_tws_provider.cpp" ^
    "native\providers\device_manager.cpp" ^
    "native\tray_icon.cpp" ^
    "native\flyout.cpp" ^
    "native\settings_wnd.cpp" ^
    "native\obj\resource.res" ^
    /link /LTCG /OPT:REF /OPT:ICF /DEBUG:NONE /NOCOFFGRPINFO /PDBALTPATH:%%_PDB%% /BREPRO /SUBSYSTEM:WINDOWS /OUT:"BatteryTray.exe"
if errorlevel 1 exit /b 1

echo [OK] Built BatteryTray.exe successfully!
