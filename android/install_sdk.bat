@echo off
rem Installs the Android SDK pieces ArcLink.apk needs (build-tools 34, platform 34).
rem Running this accepts Google's Android SDK license.
set "SDK=%LOCALAPPDATA%\Android\Sdk"
set "SM=%SDK%\cmdline-tools\latest\bin\sdkmanager.bat"
rem use the Windows certificate store so downloads work on PCs with antivirus/HTTPS scanning
set "SDKMANAGER_OPTS=-Djavax.net.ssl.trustStoreType=Windows-ROOT"
(for /l %%i in (1,1,30) do @echo y) | call "%SM%" --sdk_root="%SDK%" --licenses >nul
call "%SM%" --sdk_root="%SDK%" "build-tools;34.0.0" "platforms;android-34"
if exist "%SDK%\build-tools\34.0.0\aapt2.exe" (echo SDK OK) else (echo SDK INSTALL FAILED & exit /b 1)
