@echo off
setlocal
cd /d "%~dp0"
set "SDK=%ANDROID_HOME%"
if "%SDK%"=="" set "SDK=%LOCALAPPDATA%\Android\Sdk"
set "ADB=%SDK%\platform-tools\adb.exe"
if not exist "%ADB%" (echo ERROR: ADB not found at %ADB% & exit /b 1)
call build_apk.bat || exit /b 1
"%ADB%" devices
"%ADB%" install -r "app\build\outputs\apk\debug\app-debug.apk"
