#line 1 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\android_app\\README.md"
# AgriDose Android app

Native Kotlin/Jetpack Compose prototype for the ESP8266 firmware in the parent folder. The ESP8266 remains the authoritative controller; the app only displays status and sends authenticated configuration/maintenance requests.

## Build

Open `android_app` in Android Studio, allow Gradle to sync, and generate the Gradle wrapper if it is not present. Then run `build_apk.bat`. The scripts intentionally stop if `gradlew.bat` is absent rather than silently using an unrelated Gradle installation.

## Device connection

The default address is `http://192.168.4.1`. Router discovery/manual mDNS selection and Android Wi-Fi network approval remain platform-dependent and are not silently simulated. The login uses the firmware's HTTP Basic authentication and stores the verified address/token in Android DataStore; production deployment must replace prototype credentials and use secure transport.

## Firmware compatibility

Implemented calls include `/api/login`, `/api/status`, `/api/config`, both medicine configuration/refill endpoints, `/api/time`, `/api/pump/stop`, `/api/logs`, and the firmware's other maintenance routes in `data/Api.kt`. Operational values are read from the ESP8266; no dosing algorithm or simulated stock/water data is implemented in Android.
