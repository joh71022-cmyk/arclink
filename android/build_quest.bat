@echo off
rem Builds ArcLink-Quest.apk: the native OpenXR app for Quest (NDK + SDK build tools, no Gradle).
setlocal
cd /d "%~dp0"
set "SDK=%LOCALAPPDATA%\Android\Sdk"
if exist "%USERPROFILE%\Android\Sdk" set "SDK=%USERPROFILE%\Android\Sdk"
set "BT=%SDK%\build-tools\34.0.0"
set "JAR=%SDK%\platforms\android-34\android.jar"
set "NDK=%SDK%\ndk-r30\android-ndk-r30"
set "CXX=%NDK%\toolchains\llvm\prebuilt\windows-x86_64\bin\clang++.exe"
set "CC=%NDK%\toolchains\llvm\prebuilt\windows-x86_64\bin\clang.exe"
set "OXR=native\openxr"
if exist qbuild rmdir /s /q qbuild
mkdir qbuild\lib\arm64-v8a qbuild\res
"%CC%" --target=aarch64-linux-android30 -c -O2 -fPIC native\android_native_app_glue.c -Inative -o qbuild\glue.o || exit /b 1
"%CXX%" --target=aarch64-linux-android30 -shared -fPIC -O2 -std=c++17 -Wall -Wno-unused-variable -Wno-missing-braces -Wno-unused-function native\main.cpp qbuild\glue.o ^
  -Inative -I%OXR%\prefab\modules\headers\include -L%OXR%\jni\arm64-v8a -lopenxr_loader ^
  -landroid -llog -lEGL -lGLESv3 -lmediandk -laaudio -ljnigraphics -static-libstdc++ -u ANativeActivity_onCreate -Wl,--no-undefined ^
  -o qbuild\lib\arm64-v8a\libarclink.so || exit /b 1
copy /y %OXR%\jni\arm64-v8a\libopenxr_loader.so qbuild\lib\arm64-v8a\ >nul
"%BT%\aapt2.exe" compile --dir res -o qbuild\res\res.zip || exit /b 1
"%BT%\aapt2.exe" link -I "%JAR%" --manifest quest\AndroidManifest.xml -o qbuild\unsigned.apk qbuild\res\res.zip || exit /b 1
cd qbuild && jar uf unsigned.apk lib\arm64-v8a\libarclink.so lib\arm64-v8a\libopenxr_loader.so && cd ..
"%BT%\zipalign.exe" -f -p 4 qbuild\unsigned.apk qbuild\aligned.apk || exit /b 1
call "%BT%\apksigner.bat" sign --ks arclink.keystore --ks-pass pass:arclink --key-pass pass:arclink --out ArcLink-Quest.apk qbuild\aligned.apk || exit /b 1
echo APK OK: %~dp0ArcLink-Quest.apk
