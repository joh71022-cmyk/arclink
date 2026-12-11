@echo off
rem Creates vulkan-1.lib (import library) from the system's vulkan-1.dll, so OpenComposite links without the Vulkan SDK.
setlocal enabledelayedexpansion
cd /d "%~dp0.."
set "VSW=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
"%VSW%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath > "%TEMP%\arclink_vs.txt"
set /p VS=<"%TEMP%\arclink_vs.txt"
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set "OUT=opencomposite_src\libs\vulkan\Lib"
if not exist "%OUT%" mkdir "%OUT%"
dumpbin /exports "%SystemRoot%\System32\vulkan-1.dll" > "%TEMP%\vk_exports.txt" || exit /b 1
(echo LIBRARY vulkan-1& echo EXPORTS) > "%TEMP%\vulkan-1.def"
for /f "tokens=4" %%f in ('findstr /r /c:"^ *[0-9][0-9]* *[0-9A-F][0-9A-F]* [0-9A-F][0-9A-F]* vk" "%TEMP%\vk_exports.txt"') do echo %%f>> "%TEMP%\vulkan-1.def"
lib /nologo /def:"%TEMP%\vulkan-1.def" /machine:x64 /out:"%OUT%\vulkan-1.lib" || exit /b 1
echo VULKAN LIB OK
