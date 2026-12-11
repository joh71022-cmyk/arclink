@echo off
rem Builds ArcLink.apk with the Android SDK command-line tools (no Gradle/Android Studio needed).
setlocal
cd /d "%~dp0"
set "SDK=%LOCALAPPDATA%\Android\Sdk"
set "BT=%SDK%\build-tools\34.0.0"
set "JAR=%SDK%\platforms\android-34\android.jar"
if not exist "%BT%\aapt2.exe" (echo Android SDK build-tools 34 missing in %SDK% & exit /b 1)
if exist build rmdir /s /q build
mkdir build\res build\classes build\dex
"%BT%\aapt2.exe" compile --dir res -o build\res\res.zip || exit /b 1
"%BT%\aapt2.exe" link -I "%JAR%" --manifest AndroidManifest.xml -o build\unsigned.apk --java build\gen build\res\res.zip || exit /b 1
javac --release 11 -classpath "%JAR%" -d build\classes src\com\arclink\app\MainActivity.java build\gen\com\arclink\app\R.java || exit /b 1
dir /s /b build\classes\*.class > build\classes.txt
call "%BT%\d8.bat" --release --min-api 26 --lib "%JAR%" --output build\dex @build\classes.txt || exit /b 1
cd build\dex && jar uf ..\unsigned.apk classes.dex && cd ..\..
"%BT%\zipalign.exe" -f 4 build\unsigned.apk build\aligned.apk || exit /b 1
if not exist arclink.keystore keytool -genkeypair -keystore arclink.keystore -storepass arclink -keypass arclink -alias arclink -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=ArcLink" >nul
call "%BT%\apksigner.bat" sign --ks arclink.keystore --ks-pass pass:arclink --key-pass pass:arclink --out ArcLink.apk build\aligned.apk || exit /b 1
echo APK OK: %~dp0ArcLink.apk
