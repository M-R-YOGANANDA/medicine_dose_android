@echo off
setlocal
cd /d "%~dp0"
call install_apk.bat || exit /b 1
set "SDK=%ANDROID_HOME%"
if "%SDK%"=="" set "SDK=%LOCALAPPDATA%\Android\Sdk"
"%SDK%\platform-tools\adb.exe" shell monkey -p com.agridose.app 1
