@echo off
rem Builds OpenComposite (lets SteamVR/OpenVR games run on ArcLink XR) from source with Visual Studio + CMake/Ninja.
setlocal
cd /d "%~dp0.."
set "VSW=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
"%VSW%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath > "%TEMP%\arclink_vs.txt"
set /p VS=<"%TEMP%\arclink_vs.txt"
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
for /f "usebackq delims=" %%i in (`python -c "import cmake,os;print(cmake.CMAKE_BIN_DIR)"`) do set "PATH=%%i;%PATH%"
for /f "usebackq delims=" %%i in (`python -c "import ninja,os;print(ninja.BIN_DIR)"`) do set "PATH=%%i;%PATH%"
cmake -S opencomposite_src -B opencomposite_build -G Ninja -DCMAKE_BUILD_TYPE=Release || exit /b 1
cmake --build opencomposite_build --config Release || exit /b 1
echo OPENCOMPOSITE BUILD OK
