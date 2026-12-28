#line 1 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\android_app\\CHANGELOG.md"
# Changelog

## 1.0.0

- Created native Kotlin/Jetpack Compose Android project.
- Added Basic-authenticated Retrofit client for the ESP8266 REST API.
- Added dashboard status polling every five seconds while visible.
- Added separate VAZZ and ACIDAC dosage and refill controls.
- Added tank/schedule settings and clock synchronization.
- Added emergency stop confirmation through the firmware endpoint.
- Added operational log listing.
- Added DataStore preferences, Room log-cache schema, and Windows build/install/run scripts.
- No simulated water, stock, pump, or dosing values are used.
- Added authenticated schedule-trigger adjustment controls for current time, 30 minutes ago, 1 hour ago, and custom date/time.
- Added overdue-schedule confirmation handling without automatic pump activation.
