@echo off
setlocal
cd /d "%~dp0"
if not exist "gradlew.bat" (
  echo ERROR: gradlew.bat is missing. Open the project in Android Studio or generate the Gradle wrapper first.
  exit /b 1
)
call gradlew.bat assembleDebug
if errorlevel 1 exit /b %errorlevel%
echo APK: %cd%\app\build\outputs\apk\debug\app-debug.apk
