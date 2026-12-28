#line 1 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\RELAY_POLARITY_CHANGELOG.md"
# Relay polarity correction

## Active-LOW relay module

- Changed `RELAY_ON` to `LOW` and `RELAY_OFF` to `HIGH`.
- Preserved VAZZ on D0/GPIO16 and ACIDAC on D4/GPIO2.
- Updated startup initialization and the independent relay diagnostic sketch to leave both outputs HIGH/off.
- Kept runtime state authoritative for `pump1_running`, `pump2_running`, and `dosing_in_progress`.
- Preserved the red LED's independent active-HIGH behavior.
- Added relay command/readback diagnostics and runtime transition messages.

## Verification

- Main firmware compiled with ESP8266 Arduino Core 3.1.2 for `esp8266:esp8266:nodemcuv2`.
- Diagnostic sketch compiled with the same board/core.
- Physical relay contact switching was not tested in this environment. Test with pumps disconnected and measure GPIO voltage relative to common ground.
