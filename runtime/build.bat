@echo off
rem Builds arclink_xr.dll + test_app.exe. Uses MSVC if the Windows SDK is installed, otherwise Zig (no install needed).
cd /d "%~dp0"
set "ZIG=%LOCALAPPDATA%\ArcLinkTools\zig-x86_64-windows-0.14.1\zig.exe"
if exist "%ZIG%" goto zig
set "VSW=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
"%VSW%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath > "%TEMP%\arclink_vs.txt"
set /p VS=<"%TEMP%\arclink_vs.txt"
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul
cl /nologo /O2 /EHsc /std:c++17 /MT /LD /Iinclude arclink_xr.cpp /Fe:arclink_xr.dll /link /NOLOGO d3d11.lib dxgi.lib d3dcompiler.lib ws2_32.lib winmm.lib user32.lib gdi32.lib ole32.lib oleaut32.lib advapi32.lib mfplat.lib mfuuid.lib uuid.lib || exit /b 1
cl /nologo /O2 /EHsc /MT arclink_mic.cpp /Fe:arclink_mic.exe
cl /nologo /O2 /EHsc /std:c++17 /MT /Iinclude test_app.cpp /Fe:test_app.exe /link /NOLOGO d3d11.lib dxgi.lib d3dcompiler.lib ws2_32.lib winmm.lib user32.lib gdi32.lib ole32.lib oleaut32.lib advapi32.lib mfplat.lib mfuuid.lib uuid.lib || exit /b 1
del *.obj *.exp *.lib 2>nul
goto done
:zig
set LIBS=-ld3d11 -ldxgi -ld3dcompiler_47 -lws2_32 -lwinmm -luser32 -lgdi32 -lole32 -lmfplat -lmfuuid -loleaut32 -luuid
"%ZIG%" c++ -target x86_64-windows-gnu -O2 -std=c++17 -shared -static -Iinclude arclink_xr.cpp -o arclink_xr.dll %LIBS% || exit /b 1
"%ZIG%" c++ -target x86_64-windows-gnu -O2 -std=c++17 -static -Iinclude arclink_desktop.cpp -o arclink_desktop.exe %LIBS% || exit /b 1
"%ZIG%" c++ -target x86_64-windows-gnu -O2 -std=c++17 -static -Iinclude test_app.cpp -o test_app.exe %LIBS% || exit /b 1
del *.pdb *.lib 2>nul
:done
echo BUILD OK
