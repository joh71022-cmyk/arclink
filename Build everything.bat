@echo off
title ArcLink - build everything
rem Rebuilds the Quest app, the PC VR runtime and desktop streamer, then the installer and portable,
rem and updates ArcLink's web page with all of them. Close any VR game first.
set "ROOT=%~dp0"
echo [1/4] Quest app...
call "%ROOT%android\build_quest.bat" || goto fail
copy /y "%ROOT%android\ArcLink-Quest.apk" "%ROOT%android\ArcLink.apk" >nul || goto fail
copy /y "%ROOT%android\ArcLink-Quest.apk" "%ROOT%public\ArcLink.apk" >nul || goto fail
echo [2/4] Stopping the desktop streamer so it can be replaced...
taskkill /f /im arclink_desktop.exe >nul 2>&1
ping -n 2 127.0.0.1 >nul
echo [3/4] PC VR runtime and desktop streamer...
call "%ROOT%runtime\build.bat" || goto fail
echo [4/4] Installer, portable and web page...
powershell -NoProfile -ExecutionPolicy Bypass -File "%ROOT%tools\make_release.ps1" || goto fail
echo.
echo All done. Restart ArcLink to use the new PC parts.
pause
exit /b 0
:fail
echo.
echo BUILD FAILED - see the messages above.
pause
exit /b 1
