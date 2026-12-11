@echo off
rem Lets SteamVR-only (OpenVR) games run on ArcLink XR through OpenComposite, without SteamVR.
rem 1) Download OpenComposite yourself from its official page: https://gitlab.com/znixian/OpenOVR
rem 2) Put the folder here as runtime\OpenComposite so that runtime\OpenComposite\bin\win64\vrclient_x64.dll exists
rem 3) Run this file. Run it with "restore" to switch back to SteamVR.
setlocal
cd /d "%~dp0"
set "VRP=%LOCALAPPDATA%\openvr\openvrpaths.vrpath"
if /i "%1"=="restore" (
  if exist openvrpaths.backup (copy /y openvrpaths.backup "%VRP%" >nul & echo SteamVR restored.) else echo Nothing to restore.
  pause & exit /b
)
if not exist "OpenComposite\bin\win64\vrclient_x64.dll" (
  echo OpenComposite not found. Put it at:
  echo   %~dp0OpenComposite\bin\win64\vrclient_x64.dll
  pause & exit /b 1
)
if not exist openvrpaths.backup copy /y "%VRP%" openvrpaths.backup >nul
set "OC=%~dp0OpenComposite"
set "OC=%OC:\=\\%"
(
echo {
echo   "config" : [ "C:\\Program Files (x86)\\Steam\\config" ],
echo   "external_drivers" : null,
echo   "jsonid" : "vrpathreg",
echo   "log" : [ "C:\\Program Files (x86)\\Steam\\logs" ],
echo   "runtime" : [ "%OC%" ],
echo   "version" : 1
echo }
) > "%VRP%"
echo SteamVR-only games will now run through OpenComposite on ArcLink XR.
pause
