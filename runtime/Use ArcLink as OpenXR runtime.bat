@echo off
rem Makes ArcLink XR the system OpenXR runtime (needs admin once). Run with "restore" to put the old one back.
net session >nul 2>&1 || (powershell -Command "Start-Process '%~f0' -ArgumentList '%*' -Verb RunAs" & exit /b)
cd /d "%~dp0"
set KEY=HKLM\SOFTWARE\Khronos\OpenXR\1
if /i "%1"=="restore" (
  if exist previous_runtime.txt (
    set /p OLD=<previous_runtime.txt
    call reg add %KEY% /v ActiveRuntime /t REG_SZ /d "%%OLD%%" /f
    echo Restored previous OpenXR runtime.
  ) else echo Nothing to restore.
  pause & exit /b
)
for /f "tokens=2,*" %%a in ('reg query %KEY% /v ActiveRuntime 2^>nul ^| find "ActiveRuntime"') do echo %%b> previous_runtime.txt
reg add %KEY% /v ActiveRuntime /t REG_SZ /d "%~dp0arclink_xr.json" /f
echo.
echo ArcLink XR is now the active OpenXR runtime.
echo Start ArcLink, pick "ArcLink XR Mirror" as the source when a game is running,
echo and choose the "PC VR" view on your headset.
pause
