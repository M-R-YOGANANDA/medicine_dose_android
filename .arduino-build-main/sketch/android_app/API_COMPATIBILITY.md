#line 1 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\android_app\\API_COMPATIBILITY.md"
# Firmware API compatibility

The client targets the current `AgriDose_Complete_V11.ino` firmware and uses HTTP Basic authentication with the configured administrator credentials.

| App operation | Firmware endpoint |
|---|---|
| Login/status/configuration | `POST /api/login`, `GET /api/status`, `GET /api/config` |
| Tank and schedule settings | `POST /api/config` |
| Medicine dosage | `POST /api/medicine/vazz`, `POST /api/medicine/acidac` |
| Stock add/replace | `POST /api/medicine/vazz/refill`, `POST /api/medicine/acidac/refill` |
| Clock synchronization | `POST /api/time` |
| Testing schedule adjustment | `POST /api/schedule/adjust-trigger` |
| Emergency stop | `POST /api/pump/stop` |
| Device logs | `GET /api/logs`, `GET /api/logs/download` |

The app does not calculate doses, maintain authoritative stock, enable automation on startup, or queue offline writes. The ESP8266 remains authoritative.

## Schedule adjustment request

The app sends one of the following authenticated JSON bodies:

```json
{ "offset_minutes": 30, "confirm_overdue": true }
```

or:

```json
{ "trigger_epoch": 1735000000, "confirm_overdue": true }
```

The firmware persists the adjustment, returns the updated `original_trigger_epoch`, `next_standard_trigger_epoch`, and `next_trigger_epoch`, and preserves treatment baseline and transaction state.

## Important limitations

The workspace did not contain the referenced `android_dosing_simulator.html`, so its exact visual layout could not be inspected. The app uses a native Compose dashboard with the required firmware data and separate VAZZ/ACIDAC sections. Gradle/Android SDK tooling was not installed in this environment, so the APK was not generated or hardware-tested here.
