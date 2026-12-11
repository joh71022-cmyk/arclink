@echo off
title ArcLink - build installer and portable
rem Makes dist\ArcLink-Setup.exe and dist\ArcLink-Portable.zip from what is in this folder now,
rem and puts them (plus the Quest app) on ArcLink's web page so headsets and friends can download them.
cd /d "%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0tools\make_release.ps1" || (echo. & echo BUILD FAILED & pause & exit /b 1)
echo.
echo Done. Files are in the dist folder, and on the ArcLink web page.
pause
