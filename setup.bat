@echo off
title ArcLink setup
cd /d "%~dp0"
echo Setting up ArcLink (first run only)...
if not exist node_modules call npm install --omit=dev
rem Allow headsets/phones on your Wi-Fi to reach this PC (one admin prompt)
powershell -NoProfile -Command "Start-Process netsh -Verb RunAs -Wait -WindowStyle Hidden -ArgumentList 'advfirewall firewall add rule name=ArcLink dir=in action=allow program=\"%ProgramFiles%\nodejs\node.exe\" profile=private,public'"
rem Desktop shortcut
powershell -NoProfile -Command "$s=(New-Object -ComObject WScript.Shell).CreateShortcut([Environment]::GetFolderPath('Desktop')+'\ArcLink.lnk'); $s.TargetPath='wscript.exe'; $s.Arguments='\"%~dp0ArcLink.vbs\"'; $s.WorkingDirectory='%~dp0'; $s.IconLocation='%SystemRoot%\System32\shell32.dll,13'; $s.Save()"
echo done> .setup-done
