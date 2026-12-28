#line 1 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
/************************************************************
 * SMART DUAL MEDICINE DOSING SYSTEM
 * ----------------------------------------------------------
 * Controller : ESP8266 NodeMCU
 * Sensor     : HC-SR04 Ultrasonic Sensor
 * Pump 1     : VAZZ
 * Pump 2     : ACIDAC
 * Storage    : EEPROM + 8GB MicroSD
 * Interface  : Android Application
 * Website    : IP Address Identification Only
 *
 * REQUIRED LIBRARIES:
 * 1. ESP8266 Arduino Board Package
 * 2. ArduinoJson 6.x
 *
 * IMPORTANT SAFETY REQUIREMENTS:
 * - Relay inputs are confirmed ACTIVE LOW: LOW activates, HIGH deactivates.
 * - D4/GPIO2 is HIGH during boot, which is the safe OFF level for this module,
 *   but verify the complete relay input circuit. External protection remains
 *   recommended.
 * - Use a voltage divider on the HC-SR04 ECHO pin.
 * - Confirm both medicines are compatible and prescribed
 *   concentrations and daily limits are approved.
 * - Stock quantities are estimates based on pump runtime.
 * - Ultrasonic measurements cannot distinguish simultaneous
 *   water consumption and refilling.
 * - After power failure, a trusted clock is required.
 * - Interrupted dosing requires administrator reconciliation.
 *
 * VALIDATION STATUS:
 * This firmware is a reference implementation.
 * It has not been compiled or tested on physical hardware.
 * Do not connect medicine pumps until bench testing is complete.
 ************************************************************/

#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266mDNS.h>
#include <EEPROM.h>
#include <SPI.h>
#include <SD.h>
#include <ArduinoJson.h>
#include <time.h>
#include <math.h>
#include <stddef.h>
#include <bearssl/bearssl.h>

extern "C" {
  #include "user_interface.h"
}

// ==========================================================
// 1. PIN CONFIGURATION
// ==========================================================

#define RELAY_PUMP1     D0
#define RELAY_PUMP2     D4

#define TRIG_PIN        D1
#define ECHO_PIN        D2
#define ERROR_LED       D3

#define SD_SCK          D5
#define SD_MISO         D6
#define SD_MOSI         D7
#define SD_CS           D8

#define RELAY_ON        LOW   // Active-LOW relay inputs
#define RELAY_OFF       HIGH

#define LED_ON          HIGH
#define LED_OFF         LOW  // Active-HIGH LED wiring required

// ==========================================================
// 2. SYSTEM CONSTANTS
// ==========================================================

#define PRESET_ADMIN_USER "admin"
#define PRESET_ADMIN_PASSWORD "AgriDose@123"
#define PRESET_AP_SSID "AgriDose"
#define PRESET_AP_PASSWORD "AgriDose@456"

#define EEPROM_SIZE              4096
#define CONFIG_MAGIC             0x41475249UL
#define CONFIG_VERSION           1

#define DEFAULT_REFILL_HOURS      24
#define RECHECK_SECONDS          1800UL
#define LOW_STOCK_DAYS           4.0f

#define SENSOR_INTERVAL_MS       5000UL
#define WIFI_RETRY_MS            60000UL
#define WIFI_TIMEOUT_MS          15000UL

#define MAX_PUMP_RUNTIME_MS      300000UL
#define PUMP_GAP_MS              2000UL

#define SENSOR_FAILURE_LIMIT     5
#define SENSOR_RECOVERY_LIMIT    3

#define MIN_VALID_EPOCH          1704067200UL
#define MAX_VALID_EPOCH          2147483647UL

#define LOG_CHUNK_SIZE           1024
#define MAX_LOG_FILE_SIZE        1048576UL

#define PI_VALUE                 3.14159265358979323846

// Current prototype tank geometry. The sensor is mounted 7.5 cm above the
// tank rim, so that gap is removed from every raw distance measurement before
// calculating the water height.
#define SENSOR_TANK_GAP_CM       7.5f
#define DEFAULT_TANK_HEIGHT_CM   18.0f
#define DEFAULT_TANK_DIAMETER_CM 8.0f

// ==========================================================
// 3. DATA STRUCTURES
// ==========================================================

enum TankShape {
  CYLINDRICAL = 0,
  RECTANGULAR = 1
};

enum PumpState {
  PUMP_IDLE = 0,
  PUMP1_RUNNING,
  PUMP_WAITING,
  PUMP2_RUNNING
};

enum ScheduleMode {
  STANDARD_MODE = 0,
  CONDITIONAL_MODE = 1
};

struct MedicineConfig {

  float dosePerLitre;

  float stockML;

  float pumpFlowMLPerMinute;

  float expectedDailyConsumptionML;

  float maximumDailyDoseML;

  float dispensedTodayML;

  uint32_t lastDispensedTime;
};

struct SystemConfig {

  uint32_t magic;
  uint16_t version;

  char wifiSSID[33];
  char wifiPassword[65];

  char adminUsername[33];

  uint8_t passwordSalt[16];
  uint8_t passwordHash[32];

  char hotspotSSID[33];
  char hotspotPassword[65];

  uint8_t tankShape;

  float tankHeightCM;
  float tankRadiusCM;
  float tankLengthCM;
  float tankWidthCM;

  float sensorBottomDistanceCM;

  float fullThresholdPercent;
  float minimumWaterChangeL;

  uint16_t refillHours;

  MedicineConfig vazz;
  MedicineConfig acidac;

  bool configurationComplete;
  bool automaticDosingEnabled;
  bool compatibilityConfirmed;
};

struct RuntimeData {

  uint32_t originalTriggerTime;
  uint32_t nextStandardTrigger;
  uint32_t nextTriggerTime;

  uint32_t lastDispensedTime;

  uint32_t currentDay;
  uint32_t triggersToday;
  uint32_t dosesToday;

  uint8_t scheduleMode;

  float previousWaterLitres;
  float pendingWaterLitres;

  bool baselineEstablished;
  bool transactionPending;
  bool reconciliationRequired;

  float pendingVazzML;
  float pendingAcidacML;

  uint32_t transactionID;
};

struct PersistentData {

  SystemConfig config;
  RuntimeData runtime;

  uint32_t checksum;
};

// Keep every custom type used by a function signature above the explicit
// declarations below.  This prevents the Arduino preprocessor from emitting
// an invalid readStateBackup() prototype before StateBackup is known.
struct StateBackup {
  uint32_t generation;
  PersistentData payload;
  uint32_t crc;
};

static_assert(
  sizeof(PersistentData) <= EEPROM_SIZE,
  "EEPROM storage is too small"
);

// ==========================================================
// 4. GLOBAL VARIABLES
// ==========================================================

PersistentData data;

SystemConfig &config = data.config;
RuntimeData &runtime = data.runtime;

ESP8266WebServer server(80);

PumpState pumpState = PUMP_IDLE;

bool sdAvailable = false;
bool storageFault = false;

bool sensorError = true;
bool sensorAlarmLatched = false;
bool medicineShortage = false;

bool clockValid = false;
bool hotspotActive = false;
bool mdnsStarted = false;

bool routerConnecting = false;
bool routerConnected = false;

bool configurationFault = false;
bool runtimeLimitFault = false;

uint8_t sensorFailureCount = 0;
uint8_t sensorRecoveryCount = 0;

float waterHeightCM = 0;
float waterLitres = 0;
float tankCapacityLitres = 0;
float waterPercentage = 0;

float plannedVazzML = 0;
float plannedAcidacML = 0;

uint32_t pump1RuntimeMS = 0;
uint32_t pump2RuntimeMS = 0;

uint32_t pumpStartedMS = 0;
uint32_t pumpDeadlineMS = 0;

uint32_t lastSensorReadMS = 0;
uint32_t lastWiFiRetryMS = 0;
uint32_t wifiConnectionStartedMS = 0;

uint32_t lastLoginFailureMS = 0;
uint8_t loginFailureCount = 0;

uint32_t lastClockEpoch = 0;
uint32_t lastClockMillis = 0;
uint32_t lastRelayDiagnosticMS = 0;

bool pump1CommandedOn = false;
bool pump2CommandedOn = false;

String previousIPAddress = "";
String activeLogFile = "";

bool initialBoot = true;

// ==========================================================
// 5. BASIC UTILITIES
// ==========================================================

#line 312 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
bool elapsedMS( uint32_t start, uint32_t duration );
#line 319 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
bool deadlineReached(uint32_t deadline);
#line 324 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
bool validNumber(float value);
#line 329 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
bool validRange( float value, float minimum, float maximum );
#line 340 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
uint32_t currentEpoch();
#line 354 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
uint32_t localDayNumber(uint32_t epoch);
#line 360 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
String timestampString();
#line 387 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
String dateString();
#line 413 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void copyString( char *destination, size_t size, const String &source );
#line 428 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
String deviceID();
#line 437 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void calculatePasswordHash( const String &password, const uint8_t *salt, uint8_t *output );
#line 488 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
bool constantTimeEqual( const uint8_t *first, const uint8_t *second, size_t length );
#line 504 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void setAdminPassword(const String &password);
#line 523 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
uint32_t calculateChecksum( const uint8_t *bytes, size_t length );
#line 583 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
bool savePersistentData();
#line 605 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void setDefaultConfiguration();
#line 679 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void enforcePresetCredentials();
#line 695 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void loadPersistentData();
#line 734 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
String escapeCSV(String value);
#line 743 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
String getLogFilename();
#line 779 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
bool writeLog( const String &event, const String &details );
#line 873 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void initializeSD();
#line 924 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void setPumpRelayStates(bool pump1On, bool pump2On);
#line 977 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void reportRelayDiagnostics(bool force);
#line 992 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
bool pumpsBusy();
#line 997 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void updateErrorLED();
#line 1004 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void abortDosing(const String &reason);
#line 1029 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
float calculateWaterVolume(float heightCM);
#line 1062 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void updateTankCapacity();
#line 1069 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
bool tankIsFull();
#line 1079 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
float readDistanceCM();
#line 1113 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
float readFilteredDistance();
#line 1156 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
bool updateWaterMeasurement();
#line 1278 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handleSensorMonitoring();
#line 1296 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
bool validateMedicine( const MedicineConfig &medicine );
#line 1328 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
bool validateConfiguration();
#line 1425 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handleClock();
#line 1531 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
float calculateRemainingDays( const MedicineConfig &medicine );
#line 1547 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
bool medicineLowStock( const MedicineConfig &medicine );
#line 1557 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
bool checkMedicineStock( float vazzML, float acidacML );
#line 1567 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
bool checkDailyDoseLimits( float vazzML, float acidacML );
#line 1583 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
uint32_t refillIntervalSeconds();
#line 1588 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void advanceStandardSchedule(uint32_t now);
#line 1604 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void scheduleNextCheck(uint32_t now);
#line 1644 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void recalculateConditionalSchedule(uint32_t now);
#line 1664 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
bool startDosingTransaction( float eligibleWaterLitres );
#line 1844 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void finishDosingTransaction();
#line 1913 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handlePumpOperation();
#line 2080 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void executeScheduledTrigger();
#line 2234 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handleAutomaticDosing();
#line 2291 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void startHotspot();
#line 2343 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void stopHotspot();
#line 2361 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void startMDNS();
#line 2393 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void beginRouterConnection();
#line 2426 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void initializeWiFi();
#line 2448 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handleWiFi();
#line 2564 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void sendJSON( int status, JsonDocument &document );
#line 2585 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void sendResult( int status, bool success, const String &message );
#line 2599 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
bool readJSON(JsonDocument &document);
#line 2647 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
bool authenticateAdmin();
#line 2817 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
bool requireIdleController();
#line 2837 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handleIdentificationWebsite();
#line 2950 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handleLogin();
#line 2983 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void addMedicineStatus( JsonObject object, const MedicineConfig &medicine );
#line 3029 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handleStatus();
#line 3182 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handleGetConfiguration();
#line 3255 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void updateMedicineSettings( MedicineConfig &medicine, JsonObjectConst object );
#line 3291 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handleUpdateConfiguration();
#line 3587 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handleMedicineConfiguration( MedicineConfig &medicine, const String &name );
#line 3672 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handleVazzConfiguration();
#line 3680 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handleAcidacConfiguration();
#line 3692 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handleMedicineRefill( MedicineConfig &medicine, const String &name );
#line 3826 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handleVazzRefill();
#line 3834 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handleAcidacRefill();
#line 3846 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handleWiFiConfiguration();
#line 3943 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handlePasswordChange();
#line 3952 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handleTimeSynchronization();
#line 4034 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handleAutomationControl();
#line 4231 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handleReconciliation();
#line 4385 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handleAlerts();
#line 4538 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handleLogList();
#line 4651 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
bool validLogFilename(const String &name);
#line 4684 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handleLogDownload();
#line 4807 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handleLogSyncCompleted();
#line 4830 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handleScheduleTriggerAdjustment();
#line 4986 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void handleEmergencyStop();
#line 5010 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void initializeWebServer();
#line 5178 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void initializeRelayOutputs();
#line 5204 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void initializeHardware();
#line 5224 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void recoverSystemState();
#line 5270 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void setup();
#line 5340 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
void loop();
#line 920 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11_ActiveLow.ino"
void stopBothPumps();
#line 312 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11.ino"
bool elapsedMS(
  uint32_t start,
  uint32_t duration
) {
  return (uint32_t)(millis() - start) >= duration;
}

bool deadlineReached(uint32_t deadline) {

  return (int32_t)(millis() - deadline) >= 0;
}

bool validNumber(float value) {

  return isfinite(value);
}

bool validRange(
  float value,
  float minimum,
  float maximum
) {

  return validNumber(value) &&
         value >= minimum &&
         value <= maximum;
}

uint32_t currentEpoch() {

  time_t now = time(nullptr);

  if (
    now < MIN_VALID_EPOCH ||
    now > MAX_VALID_EPOCH
  ) {
    return 0;
  }

  return (uint32_t)now;
}

uint32_t localDayNumber(uint32_t epoch) {

  // Indian Standard Time: UTC + 5:30
  return (epoch + 19800UL) / 86400UL;
}

String timestampString() {

  uint32_t epoch = currentEpoch();

  if (epoch == 0) {

    return "UPTIME_" + String(millis() / 1000);
  }

  time_t localTime = epoch + 19800UL;

  struct tm result;

  gmtime_r(&localTime, &result);

  char buffer[32];

  strftime(
    buffer,
    sizeof(buffer),
    "%Y-%m-%d %H:%M:%S",
    &result
  );

  return String(buffer);
}

String dateString() {

  uint32_t epoch = currentEpoch();

  if (epoch == 0) {
    return "UNSYNCED";
  }

  time_t localTime = epoch + 19800UL;

  struct tm result;

  gmtime_r(&localTime, &result);

  char buffer[16];

  strftime(
    buffer,
    sizeof(buffer),
    "%Y%m%d",
    &result
  );

  return String(buffer);
}

void copyString(
  char *destination,
  size_t size,
  const String &source
) {

  if (size == 0) {
    return;
  }

  memset(destination, 0, size);

  source.toCharArray(destination, size);
}

String deviceID() {

  return String(ESP.getChipId(), HEX);
}

// ==========================================================
// 6. PASSWORD HASHING
// ==========================================================

void calculatePasswordHash(
  const String &password,
  const uint8_t *salt,
  uint8_t *output
) {

  br_sha256_context context;

  br_sha256_init(&context);

  br_sha256_update(
    &context,
    salt,
    16
  );

  br_sha256_update(
    &context,
    password.c_str(),
    password.length()
  );

  br_sha256_out(&context, output);

  // Iterated hashing to increase password guessing cost.
  // This is not a replacement for TLS or a dedicated KDF.

  for (uint16_t i = 0; i < 4096; i++) {

    br_sha256_init(&context);

    br_sha256_update(
      &context,
      output,
      32
    );

    br_sha256_update(
      &context,
      salt,
      16
    );

    br_sha256_out(&context, output);

    if (i % 256 == 0) {
      yield();
    }
  }
}

bool constantTimeEqual(
  const uint8_t *first,
  const uint8_t *second,
  size_t length
) {

  uint8_t difference = 0;

  for (size_t i = 0; i < length; i++) {

    difference |= first[i] ^ second[i];
  }

  return difference == 0;
}

void setAdminPassword(const String &password) {

  for (uint8_t i = 0; i < 16; i++) {

    config.passwordSalt[i] =
      os_random() & 0xFF;
  }

  calculatePasswordHash(
    password,
    config.passwordSalt,
    config.passwordHash
  );
}

// ==========================================================
// 7. EEPROM STORAGE
// ==========================================================

uint32_t calculateChecksum(
  const uint8_t *bytes,
  size_t length
) {

  uint32_t crc = 0xFFFFFFFFUL;

  for (size_t i = 0; i < length; i++) {

    crc ^= bytes[i];

    for (uint8_t bit = 0; bit < 8; bit++) {

      if (crc & 1) {

        crc = (crc >> 1) ^ 0xEDB88320UL;

      } else {

        crc >>= 1;
      }
    }
  }

  return ~crc;
}

uint32_t backupGeneration = 0;

bool readStateBackup(const char *path, StateBackup &record);
bool backupStateToSD();

bool readStateBackup(const char *path, StateBackup &record) {
  File f = SD.open(path, FILE_READ);
  if (!f) return false;
  bool ok = f.size() == sizeof(record) && f.read((uint8_t*)&record, sizeof(record)) == sizeof(record);
  f.close();
  return ok && record.crc == calculateChecksum((const uint8_t*)&record, offsetof(StateBackup, crc)) &&
    record.payload.config.magic == CONFIG_MAGIC && record.payload.config.version == CONFIG_VERSION &&
    record.payload.checksum == calculateChecksum((const uint8_t*)&record.payload, offsetof(PersistentData, checksum));
}

bool backupStateToSD() {
  if (!sdAvailable) return true;
  StateBackup record = {};
  record.generation = ++backupGeneration;
  record.payload = data;
  record.crc = calculateChecksum((const uint8_t*)&record, offsetof(StateBackup, crc));
  const char *path = (record.generation & 1) ? "/stateA.bin" : "/stateB.bin";
  if (SD.exists(path) && !SD.remove(path)) return false;
  File f = SD.open(path, FILE_WRITE);
  if (!f) return false;
  bool ok = f.write((const uint8_t*)&record, sizeof(record)) == sizeof(record);
  f.flush(); f.close();
  StateBackup check;
  return ok && readStateBackup(path, check) && check.generation == record.generation;
}

bool eepromWasInvalid = false;

bool savePersistentData() {

  data.checksum = calculateChecksum(
    (const uint8_t *)&data,
    offsetof(PersistentData, checksum)
  );

  EEPROM.put(0, data);

  bool success = EEPROM.commit();

  if (!success) {

    storageFault = true;

    Serial.println("EEPROM_SAVE_FAILED");
  }

  if (success && !backupStateToSD()) { storageFault = true; return false; }
  return success;
}

void setDefaultConfiguration() {

  memset(&data, 0, sizeof(data));

  config.magic = CONFIG_MAGIC;
  config.version = CONFIG_VERSION;

  copyString(
    config.adminUsername,
    sizeof(config.adminUsername),
    "admin"
  );

  String adminPassword = String(PRESET_ADMIN_PASSWORD);

  setAdminPassword(adminPassword);

  copyString(
    config.hotspotSSID,
    sizeof(config.hotspotSSID),
    PRESET_AP_SSID
  );

  copyString(
    config.hotspotPassword,
    sizeof(config.hotspotPassword),
    PRESET_AP_PASSWORD
  );

  config.tankShape = CYLINDRICAL;

  config.tankHeightCM = DEFAULT_TANK_HEIGHT_CM;
  // The supplied 8 cm dimension is the tank diameter, not the radius.
  config.tankRadiusCM = DEFAULT_TANK_DIAMETER_CM / 2.0f;

  config.tankLengthCM = 100;
  config.tankWidthCM = 100;

  config.sensorBottomDistanceCM =
    DEFAULT_TANK_HEIGHT_CM + SENSOR_TANK_GAP_CM;

  config.fullThresholdPercent = 98;
  config.minimumWaterChangeL = 2;

  config.refillHours = DEFAULT_REFILL_HOURS;

  // No medicine dosing enabled by default.

  config.vazz.dosePerLitre = 0;
  config.acidac.dosePerLitre = 0;

  config.vazz.stockML = 0;
  config.acidac.stockML = 0;

  config.vazz.pumpFlowMLPerMinute = 0;
  config.acidac.pumpFlowMLPerMinute = 0;

  config.vazz.expectedDailyConsumptionML = 0;
  config.acidac.expectedDailyConsumptionML = 0;

  config.vazz.maximumDailyDoseML = 0;
  config.acidac.maximumDailyDoseML = 0;

  config.configurationComplete = false;
  config.automaticDosingEnabled = false;
  config.compatibilityConfirmed = false;

  runtime.scheduleMode = STANDARD_MODE;

  savePersistentData();

  // Credentials are intentionally not printed to Serial, webpages, or logs.
}

void enforcePresetCredentials() {
  uint8_t expected[32];
  calculatePasswordHash(String(PRESET_ADMIN_PASSWORD), config.passwordSalt, expected);
  bool changed = strcmp(config.adminUsername, PRESET_ADMIN_USER) != 0 ||
    strcmp(config.hotspotSSID, PRESET_AP_SSID) != 0 ||
    strcmp(config.hotspotPassword, PRESET_AP_PASSWORD) != 0 ||
    !constantTimeEqual(expected, config.passwordHash, 32);
  if (!changed) return;
  copyString(config.adminUsername, sizeof(config.adminUsername), PRESET_ADMIN_USER);
  copyString(config.hotspotSSID, sizeof(config.hotspotSSID), PRESET_AP_SSID);
  copyString(config.hotspotPassword, sizeof(config.hotspotPassword), PRESET_AP_PASSWORD);
  setAdminPassword(String(PRESET_ADMIN_PASSWORD));
  config.automaticDosingEnabled = false;
  savePersistentData();
}

void loadPersistentData() {

  EEPROM.begin(EEPROM_SIZE);

  EEPROM.get(0, data);

  uint32_t checksum = calculateChecksum(
    (const uint8_t *)&data,
    offsetof(PersistentData, checksum)
  );

  bool valid =
    config.magic == CONFIG_MAGIC &&
    config.version == CONFIG_VERSION &&
    checksum == data.checksum;

  if (!valid) {
    eepromWasInvalid = true;
    setDefaultConfiguration();

    return;
  }

  if (runtime.transactionPending) {

    runtime.reconciliationRequired = true;

    config.automaticDosingEnabled = false;

    savePersistentData();
  }

  Serial.println("EEPROM_CONFIGURATION_LOADED");
}

// ==========================================================
// 8. SD CARD AND LOG MANAGEMENT
// ==========================================================

String escapeCSV(String value) {

  value.replace("\"", "\"\"");
  value.replace("\r", " ");
  value.replace("\n", " ");

  return "\"" + value + "\"";
}

String getLogFilename() {

  String date = dateString();

  for (uint16_t index = 0; index < 1000; index++) {

    String path =
      "/logs/" +
      date +
      "_" +
      String(index) +
      ".csv";

    if (!SD.exists(path.c_str())) {
      return path;
    }

    File file = SD.open(path.c_str(), FILE_READ);

    if (!file) {
      continue;
    }

    uint32_t size = file.size();

    file.close();

    if (size < MAX_LOG_FILE_SIZE) {

      return path;
    }
  }

  return "";
}

bool writeLog(
  const String &event,
  const String &details
) {

  String line =
    escapeCSV(timestampString()) + "," +
    String(millis()) + "," +
    escapeCSV(event) + "," +
    escapeCSV(details);

  Serial.println(line);

  if (!sdAvailable) {

    storageFault = true;

    return false;
  }

  if (activeLogFile.length() == 0 ||
      activeLogFile.indexOf(dateString()) < 0) {

    activeLogFile = getLogFilename();
  }

  if (activeLogFile.length() == 0) {

    storageFault = true;

    return false;
  }

  File file = SD.open(
    activeLogFile.c_str(),
    FILE_WRITE
  );

  if (!file) {

    storageFault = true;

    return false;
  }

  if (file.size() >= MAX_LOG_FILE_SIZE) {

    file.close();

    activeLogFile = getLogFilename();

    if (activeLogFile.length() == 0) {

      storageFault = true;

      return false;
    }

    file = SD.open(
      activeLogFile.c_str(),
      FILE_WRITE
    );
  }

  if (!file) {

    storageFault = true;

    return false;
  }

  if (file.size() == 0) {

    file.println(
      "timestamp,uptime_ms,event,details"
    );
  }

  size_t written = file.println(line);

  file.flush();

  file.close();

  if (written < line.length()) {

    storageFault = true;

    return false;
  }

  return true;
}

void initializeSD() {

  SPI.begin();

  sdAvailable = SD.begin(SD_CS);

  if (!sdAvailable) {

    storageFault = true;

    Serial.println("SD_CARD_INITIALIZATION_FAILED");

    return;
  }

  if (!SD.exists("/logs")) {

    if (!SD.mkdir("/logs")) {

      storageFault = true;

      return;
    }
  }

  StateBackup a, b;
  bool va = readStateBackup("/stateA.bin", a);
  bool vb = readStateBackup("/stateB.bin", b);
  if (va || vb) {
    const StateBackup &latest = (va && (!vb || a.generation >= b.generation)) ? a : b;
    backupGeneration = latest.generation;
    if (eepromWasInvalid) {
      data = latest.payload;
      config.automaticDosingEnabled = false;
      runtime.reconciliationRequired = true;
      enforcePresetCredentials();
      savePersistentData();
    }
  }
  if (!backupStateToSD()) storageFault = true;

  writeLog(
    "SD_CARD_INITIALIZED",
    "MicroSD ready"
  );
}

// ==========================================================
// 9. PUMP SAFETY FUNCTIONS
// ==========================================================

void setPumpRelayStates(bool pump1On, bool pump2On) {
  // Never permit both active-LOW relay outputs at the same time.
  if (pump1On && pump2On) {
    pump1On = false;
    pump2On = false;
  }

  digitalWrite(RELAY_PUMP1, pump1On ? RELAY_ON : RELAY_OFF);
  digitalWrite(RELAY_PUMP2, pump2On ? RELAY_ON : RELAY_OFF);

  bool changed =
    pump1CommandedOn != pump1On ||
    pump2CommandedOn != pump2On;

  bool pump1Stopped = pump1CommandedOn && !pump1On;
  bool pump2Stopped = pump2CommandedOn && !pump2On;

  pump1CommandedOn = pump1On;
  pump2CommandedOn = pump2On;

  if (changed) {
    if (pump1Stopped) {
      Serial.println("PUMP1_DEACTIVATED");
    }
    if (pump2Stopped) {
      Serial.println("PUMP2_DEACTIVATED");
    }

    Serial.println(
      String("PUMP1_COMMAND=") + (pump1On ? "ON" : "OFF") +
      "; PUMP2_COMMAND=" + (pump2On ? "ON" : "OFF")
    );
    Serial.println(
      String("GPIO16_OUTPUT=") + digitalRead(RELAY_PUMP1) +
      "; GPIO2_OUTPUT=" + digitalRead(RELAY_PUMP2)
    );

    if (pump1On) {
      Serial.println("PUMP1_ACTIVATED");
    } else if (pump2On) {
      Serial.println("PUMP2_ACTIVATED");
    } else {
      Serial.println("ALL_PUMPS_STOPPED");
    }
  }
}

void stopBothPumps(const char *reason = "unspecified") {
  setPumpRelayStates(false, false);
  pumpState = PUMP_IDLE;
  Serial.println(String("STOP_REASON=") + reason);
}

void reportRelayDiagnostics(bool force) {
  if (!force && !elapsedMS(lastRelayDiagnosticMS, 10000UL)) {
    return;
  }

  lastRelayDiagnosticMS = millis();
  Serial.println(
    String("RELAY_STATUS; PUMP_STATE=") + pumpState +
    "; GPIO16_READBACK=" + digitalRead(RELAY_PUMP1) +
    "; GPIO2_READBACK=" + digitalRead(RELAY_PUMP2) +
    "; AUTOMATIC_DOSING=" + (config.automaticDosingEnabled ? "ON" : "OFF") +
    "; TRANSACTION_PENDING=" + (runtime.transactionPending ? "YES" : "NO")
  );
}

bool pumpsBusy() {

  return pumpState != PUMP_IDLE;
}

void updateErrorLED() {

  // Physical LED is reserved for confirmed ultrasonic failure.
  // Other faults remain available through the API and safety interlocks.
  digitalWrite(ERROR_LED, sensorAlarmLatched ? LED_ON : LED_OFF);
}

void abortDosing(const String &reason) {

  stopBothPumps(reason.c_str());

  if (runtime.transactionPending) {

    runtime.reconciliationRequired = true;

    config.automaticDosingEnabled = false;

    savePersistentData();
  }

  writeLog(
    "DOSING_ABORTED",
    reason
  );

  updateErrorLED();
}

// ==========================================================
// 10. WATER TANK CALCULATIONS
// ==========================================================

float calculateWaterVolume(float heightCM) {

  if (!validNumber(heightCM)) {
    return 0;
  }

  heightCM = constrain(
    heightCM,
    0.0f,
    config.tankHeightCM
  );

  float volumeCM3 = 0;

  if (config.tankShape == CYLINDRICAL) {

    volumeCM3 =
      PI_VALUE *
      config.tankRadiusCM *
      config.tankRadiusCM *
      heightCM;

  } else {

    volumeCM3 =
      config.tankLengthCM *
      config.tankWidthCM *
      heightCM;
  }

  return volumeCM3 / 1000.0f;
}

void updateTankCapacity() {

  tankCapacityLitres = calculateWaterVolume(
    config.tankHeightCM
  );
}

bool tankIsFull() {

  return waterPercentage >=
         config.fullThresholdPercent;
}

// ==========================================================
// 11. ULTRASONIC SENSOR
// ==========================================================

float readDistanceCM() {

  digitalWrite(TRIG_PIN, LOW);

  delayMicroseconds(2);

  digitalWrite(TRIG_PIN, HIGH);

  delayMicroseconds(10);

  digitalWrite(TRIG_PIN, LOW);

  unsigned long duration = pulseIn(
    ECHO_PIN,
    HIGH,
    30000UL
  );

  if (duration == 0) {

    return NAN;
  }

  float distance =
    duration * 0.0343f / 2.0f;

  if (!validRange(distance, 2, 400)) {

    return NAN;
  }

  return distance;
}

float readFilteredDistance() {

  float values[5];

  uint8_t validCount = 0;

  for (uint8_t i = 0; i < 5; i++) {

    float value = readDistanceCM();

    if (validNumber(value)) {

      values[validCount++] = value;
    }

    delay(60);

    yield();
  }

  if (validCount < 3) {

    return NAN;
  }

  for (uint8_t i = 0; i < validCount; i++) {

    for (uint8_t j = i + 1; j < validCount; j++) {

      if (values[j] < values[i]) {

        float temporary = values[i];

        values[i] = values[j];

        values[j] = temporary;
      }
    }
  }

  return values[validCount / 2];
}

bool updateWaterMeasurement() {
  static bool sampled = false;
  if (sampled && !elapsedMS(lastSensorReadMS, SENSOR_INTERVAL_MS)) return !sensorError;
  sampled = true;
  lastSensorReadMS = millis();
  

  float distance = readFilteredDistance();
Serial.print("Distance: ");
Serial.print(distance);
Serial.println(" cm");

Serial.print("Tank Height: ");
Serial.println(config.tankHeightCM);

Serial.print("Sensor Bottom Distance: ");
Serial.println(config.sensorBottomDistanceCM);

  // Convert the raw sensor reading to distance below the tank rim. The
  // 7.5 cm air gap must not be counted as part of the tank's water column.
  float adjustedDistance =
    distance - SENSOR_TANK_GAP_CM;

  bool valid =
    validNumber(adjustedDistance) &&
    adjustedDistance <= config.tankHeightCM + 3 &&
    adjustedDistance >= -3;

  if (!valid) {

    sensorRecoveryCount = 0;

    if (sensorFailureCount < 255) {

      sensorFailureCount++;
    }

    // Immediately stop an active dosing operation
    // when a measurement becomes invalid.

    if (pumpsBusy()) {

      sensorError = true;

      abortDosing(
        "Invalid ultrasonic measurement"
      );
    }

    if (
      sensorFailureCount >=
      SENSOR_FAILURE_LIMIT
    ) {

      if (!sensorAlarmLatched) {

        writeLog(
          "ULTRASONIC_SENSOR_ERROR",
          "No reliable water measurement"
        );
      }

      sensorError = true;
      sensorAlarmLatched = true;
    }

    // Block dosing immediately, even before the visible alarm threshold.
    sensorError = true;
    updateErrorLED();

    return false;
  }

  sensorFailureCount = 0;
  sensorAlarmLatched = false;
  updateErrorLED();

  waterHeightCM =
    config.tankHeightCM - adjustedDistance;

  waterHeightCM = constrain(
    waterHeightCM,
    0.0f,
    config.tankHeightCM
  );

  updateTankCapacity();

  waterLitres =
    calculateWaterVolume(waterHeightCM);

  waterPercentage =
    tankCapacityLitres > 0
    ? waterLitres / tankCapacityLitres * 100
    : 0;

  if (sensorError) {

    sensorRecoveryCount++;

    if (
      sensorRecoveryCount >=
      SENSOR_RECOVERY_LIMIT
    ) {

      sensorError = false;
      sensorAlarmLatched = false;

      sensorRecoveryCount = 0;

      writeLog(
        "ULTRASONIC_SENSOR_RECOVERED",
        "Reliable measurements restored"
      );
    }
  }

  updateErrorLED();

  return !sensorError;
}

void handleSensorMonitoring() {

  if (!elapsedMS(
    lastSensorReadMS,
    SENSOR_INTERVAL_MS
  )) {

    return;
  }

  updateWaterMeasurement();
  
}

// ==========================================================
// 12. CONFIGURATION VALIDATION
// ==========================================================

bool validateMedicine(
  const MedicineConfig &medicine
) {

  return
    validRange(
      medicine.dosePerLitre,
      0.000001f,
      1000
    ) &&
    validRange(
      medicine.stockML,
      0,
      10000000
    ) &&
    validRange(
      medicine.pumpFlowMLPerMinute,
      0.01f,
      100000
    ) &&
    validRange(
      medicine.expectedDailyConsumptionML,
      0.01f,
      10000000
    ) &&
    validRange(
      medicine.maximumDailyDoseML,
      0.01f,
      10000000
    );
}

bool validateConfiguration() {

  if (
    config.tankShape != CYLINDRICAL &&
    config.tankShape != RECTANGULAR
  ) {

    return false;
  }

  if (!validRange(
    config.tankHeightCM,
    5,
    380
  )) {

    return false;
  }

  if (!validRange(
    config.sensorBottomDistanceCM,
    config.tankHeightCM + 2,
    400
  )) {

    return false;
  }

  if (config.tankShape == CYLINDRICAL) {

    if (!validRange(
      config.tankRadiusCM,
      1,
      1000
    )) {

      return false;
    }

  } else {

    if (
      !validRange(
        config.tankLengthCM,
        1,
        2000
      ) ||
      !validRange(
        config.tankWidthCM,
        1,
        2000
      )
    ) {

      return false;
    }
  }

  if (
    config.refillHours < 1 ||
    config.refillHours > 168
  ) {

    return false;
  }

  if (
    !validRange(
      config.fullThresholdPercent,
      90,
      100
    ) ||
    !validRange(
      config.minimumWaterChangeL,
      0.01f,
      1000
    )
  ) {

    return false;
  }

  if (
    !validateMedicine(config.vazz) ||
    !validateMedicine(config.acidac)
  ) {

    return false;
  }

  return true;
}

// ==========================================================
// 13. CLOCK AND DAILY COUNTERS
// ==========================================================

void handleClock() {

  uint32_t now = currentEpoch();

  if (now == 0) {

    if (clockValid && pumpsBusy()) {

      abortDosing("Clock unavailable");
    }

    clockValid = false;

    return;
  }

  if (clockValid && lastClockEpoch != 0) {

    uint32_t expected =
      lastClockEpoch +
      (millis() - lastClockMillis) / 1000;

    int64_t difference =
      (int64_t)now - expected;

    if (
      difference < -120 ||
      difference > 120
    ) {

      config.automaticDosingEnabled = false;

      runtime.reconciliationRequired = true;

      if (pumpsBusy()) {

        abortDosing("Unexpected clock change");

      } else {

        savePersistentData();
      }

      writeLog(
        "CLOCK_CHANGE_DETECTED",
        "Administrator review required"
      );
    }
  }

  if (!clockValid) {

    writeLog(
      "CLOCK_SYNCHRONIZED",
      String(now)
    );
  }

  clockValid = true;

  lastClockEpoch = now;
  lastClockMillis = millis();

  uint32_t day = localDayNumber(now);

  if (runtime.currentDay != day) {

    if (pumpsBusy()) {
      return;
    }

    if (
      runtime.currentDay != 0 &&
      day < runtime.currentDay
    ) {

      config.automaticDosingEnabled = false;

      runtime.reconciliationRequired = true;

      savePersistentData();

      return;
    }

    runtime.currentDay = day;

    runtime.triggersToday = 0;
    runtime.dosesToday = 0;

    config.vazz.dispensedTodayML = 0;
    config.acidac.dispensedTodayML = 0;

    savePersistentData();

    writeLog(
      "DAILY_COUNTERS_RESET",
      String(day)
    );
  }
}

// ==========================================================
// 14. MEDICINE STOCK MANAGEMENT
// ==========================================================

float calculateRemainingDays(
  const MedicineConfig &medicine
) {

  if (
    medicine.expectedDailyConsumptionML <= 0
  ) {

    return -1;
  }

  return
    medicine.stockML /
    medicine.expectedDailyConsumptionML;
}

bool medicineLowStock(
  const MedicineConfig &medicine
) {

  float days = calculateRemainingDays(medicine);

  return days >= 0 &&
         days <= LOW_STOCK_DAYS;
}

bool checkMedicineStock(
  float vazzML,
  float acidacML
) {

  return
    config.vazz.stockML >= vazzML &&
    config.acidac.stockML >= acidacML;
}

bool checkDailyDoseLimits(
  float vazzML,
  float acidacML
) {

  return
    config.vazz.dispensedTodayML + vazzML <=
      config.vazz.maximumDailyDoseML &&
    config.acidac.dispensedTodayML + acidacML <=
      config.acidac.maximumDailyDoseML;
}

// ==========================================================
// 15. TRIGGER SCHEDULING
// ==========================================================

uint32_t refillIntervalSeconds() {

  return (uint32_t)config.refillHours * 3600UL;
}

void advanceStandardSchedule(uint32_t now) {

  uint32_t interval = refillIntervalSeconds();

  if (runtime.nextStandardTrigger == 0) {

    runtime.nextStandardTrigger =
      now + interval;
  }

  while (runtime.nextStandardTrigger <= now) {

    runtime.nextStandardTrigger += interval;
  }
}

void scheduleNextCheck(uint32_t now) {

  advanceStandardSchedule(now);

  if (tankIsFull()) {

    runtime.scheduleMode = STANDARD_MODE;

    runtime.nextTriggerTime =
      runtime.nextStandardTrigger;

    writeLog(
      "STANDARD_TRIGGER_SCHEDULED",
      "Next epoch=" +
      String(runtime.nextTriggerTime)
    );

  } else {

    runtime.scheduleMode = CONDITIONAL_MODE;

    uint32_t nextRecheck =
      now + RECHECK_SECONDS;

    runtime.nextTriggerTime =
      min(
        nextRecheck,
        runtime.nextStandardTrigger
      );

    writeLog(
      "CONDITIONAL_TRIGGER_SCHEDULED",
      "Next epoch=" +
      String(runtime.nextTriggerTime)
    );
  }
}

// Recalculate only the operational recheck while preserving the existing
// treated-water baseline and standard trigger anchor.
void recalculateConditionalSchedule(uint32_t now) {
  runtime.scheduleMode = CONDITIONAL_MODE;
  uint32_t nextRecheck =
    now + (uint32_t)RECHECK_SECONDS;

  runtime.nextTriggerTime =
    nextRecheck < runtime.nextStandardTrigger
    ? nextRecheck
    : runtime.nextStandardTrigger;

  writeLog(
    "CONDITIONAL_TRIGGER_SCHEDULED",
    "Next epoch=" + String(runtime.nextTriggerTime)
  );
}

// ==========================================================
// 16. SEQUENTIAL MEDICINE DISPENSING
// ==========================================================

bool startDosingTransaction(
  float eligibleWaterLitres
) {

  if (
    pumpsBusy() ||
    sensorError ||
    storageFault ||
    !clockValid ||
    runtime.reconciliationRequired ||
    !config.automaticDosingEnabled ||
    !config.compatibilityConfirmed
  ) {

    return false;
  }

  if (
    !validNumber(eligibleWaterLitres) ||
    eligibleWaterLitres <= 0
  ) {

    return false;
  }

  plannedVazzML =
    eligibleWaterLitres *
    config.vazz.dosePerLitre;

  plannedAcidacML =
    eligibleWaterLitres *
    config.acidac.dosePerLitre;

  if (
    !validNumber(plannedVazzML) ||
    !validNumber(plannedAcidacML)
  ) {

    return false;
  }

  if (!checkMedicineStock(
    plannedVazzML,
    plannedAcidacML
  )) {

    medicineShortage = true;

    stopBothPumps();

    writeLog(
      "MEDICINE_SHORTAGE",
      "Required VAZZ=" +
      String(plannedVazzML, 3) +
      "; Required ACIDAC=" +
      String(plannedAcidacML, 3)
    );

    updateErrorLED();

    return false;
  }

  medicineShortage = false;

  if (!checkDailyDoseLimits(
    plannedVazzML,
    plannedAcidacML
  )) {

    runtimeLimitFault = true;

    writeLog(
      "DAILY_DOSE_LIMIT_REACHED",
      "Both pumps blocked"
    );

    updateErrorLED();

    return false;
  }

  double duration1 =
    plannedVazzML /
    config.vazz.pumpFlowMLPerMinute *
    60000.0;

  double duration2 =
    plannedAcidacML /
    config.acidac.pumpFlowMLPerMinute *
    60000.0;

  if (
    !isfinite(duration1) ||
    !isfinite(duration2) ||
    duration1 < 100 ||
    duration2 < 100 ||
    duration1 > MAX_PUMP_RUNTIME_MS ||
    duration2 > MAX_PUMP_RUNTIME_MS
  ) {

    runtimeLimitFault = true;

    writeLog(
      "PUMP_RUNTIME_LIMIT_ERROR",
      "Calculated runtime outside limits"
    );

    updateErrorLED();

    return false;
  }

  pump1RuntimeMS = (uint32_t)duration1;
  pump2RuntimeMS = (uint32_t)duration2;

  runtime.transactionID++;

  runtime.transactionPending = true;

  runtime.pendingVazzML = plannedVazzML;
  runtime.pendingAcidacML = plannedAcidacML;

  runtime.pendingWaterLitres = waterLitres;

  // Persist transaction before activating either pump.

  if (!savePersistentData()) {

    abortDosing(
      "Cannot save dosing transaction"
    );

    return false;
  }

  if (!writeLog(
    "DOSING_TRANSACTION_STARTED",
    "ID=" + String(runtime.transactionID) +
    "; Eligible water L=" +
    String(eligibleWaterLitres, 3) +
    "; VAZZ ml=" +
    String(plannedVazzML, 3) +
    "; ACIDAC ml=" +
    String(plannedAcidacML, 3)
  )) {

    abortDosing(
      "Cannot record dosing transaction"
    );

    return false;
  }

  if (!writeLog(
    "VAZZ_PUMP_START",
    "Runtime ms=" +
    String(pump1RuntimeMS)
  )) {

    abortDosing(
      "Cannot record pump start"
    );

    return false;
  }

  pumpState = PUMP1_RUNNING;

  pumpStartedMS = millis();

  pumpDeadlineMS =
    pumpStartedMS + pump1RuntimeMS;

  setPumpRelayStates(true, false);
  Serial.println("PUMP1_RUNTIME_MS=" + String(pump1RuntimeMS));

  return true;
}

void finishDosingTransaction() {

  stopBothPumps();

  uint32_t now = currentEpoch();

  runtime.lastDispensedTime = now;

  runtime.dosesToday++;

  runtime.previousWaterLitres =
    runtime.pendingWaterLitres;

  runtime.baselineEstablished = true;

  runtime.transactionPending = false;

  runtime.pendingVazzML = 0;
  runtime.pendingAcidacML = 0;

  runtime.pendingWaterLitres = 0;

  scheduleNextCheck(now);

  if (!savePersistentData()) {

    runtime.reconciliationRequired = true;

    config.automaticDosingEnabled = false;

    return;
  }

  writeLog(
    "DOSING_TRANSACTION_COMPLETED",
    "ID=" + String(runtime.transactionID) +
    "; VAZZ ml=" +
    String(plannedVazzML, 3) +
    "; ACIDAC ml=" +
    String(plannedAcidacML, 3)
  );

  if (medicineLowStock(config.vazz)) {

    writeLog(
      "VAZZ_LOW_STOCK",
      "Estimated days=" +
      String(
        calculateRemainingDays(config.vazz),
        2
      )
    );
  }

  if (medicineLowStock(config.acidac)) {

    writeLog(
      "ACIDAC_LOW_STOCK",
      "Estimated days=" +
      String(
        calculateRemainingDays(config.acidac),
        2
      )
    );
  }

  updateErrorLED();
}

void handlePumpOperation() {

  if (pumpState == PUMP_IDLE) {
    return;
  }

  if (
    sensorError ||
    storageFault ||
    !clockValid ||
    !config.automaticDosingEnabled ||
    !runtime.transactionPending
  ) {

    abortDosing("Safety interlock activated");

    return;
  }

  if (!deadlineReached(pumpDeadlineMS)) {

    return;
  }

  uint32_t now = currentEpoch();

  switch (pumpState) {

    case PUMP1_RUNNING: {

      setPumpRelayStates(false, false);

      config.vazz.stockML = max(
        0.0f,
        config.vazz.stockML - plannedVazzML
      );

      config.vazz.dispensedTodayML +=
        plannedVazzML;

      config.vazz.lastDispensedTime = now;

      runtime.pendingVazzML = 0;

      if (!savePersistentData()) {

        abortDosing("VAZZ stock save failed");

        return;
      }

      if (!writeLog(
        "VAZZ_PUMP_COMPLETED",
        "Estimated dispensed ml=" +
        String(plannedVazzML, 3) +
        "; Remaining ml=" +
        String(config.vazz.stockML, 3)
      )) {

        abortDosing("VAZZ completion log failed");

        return;
      }

      pumpState = PUMP_WAITING;

      pumpDeadlineMS =
        millis() + PUMP_GAP_MS;

      break;
    }

    case PUMP_WAITING: {

      if (
        config.acidac.stockML <
        plannedAcidacML
      ) {

        medicineShortage = true;

        abortDosing("ACIDAC stock insufficient");

        return;
      }

      if (!writeLog(
        "ACIDAC_PUMP_START",
        "Runtime ms=" +
        String(pump2RuntimeMS)
      )) {

        abortDosing("ACIDAC start log failed");

        return;
      }

      pumpState = PUMP2_RUNNING;

      pumpStartedMS = millis();

      pumpDeadlineMS =
        pumpStartedMS + pump2RuntimeMS;

      setPumpRelayStates(false, true);
      Serial.println("PUMP2_RUNTIME_MS=" + String(pump2RuntimeMS));

      break;
    }

    case PUMP2_RUNNING: {

      setPumpRelayStates(false, false);

      config.acidac.stockML = max(
        0.0f,
        config.acidac.stockML -
        plannedAcidacML
      );

      config.acidac.dispensedTodayML +=
        plannedAcidacML;

      config.acidac.lastDispensedTime = now;

      runtime.pendingAcidacML = 0;

      if (!savePersistentData()) {

        abortDosing("ACIDAC stock save failed");

        return;
      }

      if (!writeLog(
        "ACIDAC_PUMP_COMPLETED",
        "Estimated dispensed ml=" +
        String(plannedAcidacML, 3) +
        "; Remaining ml=" +
        String(config.acidac.stockML, 3)
      )) {

        abortDosing(
          "ACIDAC completion log failed"
        );

        return;
      }

      finishDosingTransaction();

      break;
    }

    default: {

      abortDosing("Invalid pump state");

      break;
    }
  }
}

// ==========================================================
// 17. AUTOMATIC DOSING DECISION ENGINE
// ==========================================================

void executeScheduledTrigger() {

  uint32_t now = currentEpoch();

  if (
    now == 0 ||
    pumpsBusy() ||
    !config.automaticDosingEnabled ||
    runtime.reconciliationRequired ||
    storageFault
  ) {

    return;
  }

  runtime.triggersToday++;

  writeLog(
    "TRIGGER_EXECUTED",
    "Mode=" +
    String(runtime.scheduleMode)
  );

  if (!updateWaterMeasurement()) {

    runtime.nextTriggerTime =
      now + RECHECK_SECONDS;

    savePersistentData();

    writeLog(
      "TRIGGER_SKIPPED",
      "Sensor measurement unavailable"
    );

    return;
  }

  writeLog(
    "WATER_MEASURED",
    "Water L=" +
    String(waterLitres, 3) +
    "; Level percent=" +
    String(waterPercentage, 2)
  );

  bool standardTrigger =
    now >= runtime.nextStandardTrigger;

  if (standardTrigger) {

    runtime.originalTriggerTime =
      runtime.nextStandardTrigger;

    advanceStandardSchedule(now);

    writeLog(
      "STANDARD_TRIGGER",
      "Original scheduled epoch=" +
      String(runtime.originalTriggerTime)
    );
  }

  float eligibleWaterLitres = 0;

  if (!runtime.baselineEstablished) {

    // Initial dosing is permitted only after the
    // administrator confirms untreated water.

    eligibleWaterLitres = waterLitres;

    writeLog(
      "INITIAL_WATER_DOSE",
      "Eligible water L=" +
      String(eligibleWaterLitres, 3)
    );

  } else {

    float difference =
      waterLitres -
      runtime.previousWaterLitres;

    if (
      difference >=
      config.minimumWaterChangeL
    ) {

      eligibleWaterLitres = difference;

      writeLog(
        "WATER_INCREASE_DETECTED",
        "Previous L=" +
        String(runtime.previousWaterLitres, 3) +
        "; Current L=" +
        String(waterLitres, 3) +
        "; Increase L=" +
        String(difference, 3)
      );

    } else if (
      difference <=
      -config.minimumWaterChangeL
    ) {

      runtime.previousWaterLitres =
        waterLitres;

      writeLog(
        "WATER_DECREASE_DETECTED",
        "No additional medicine"
      );

    } else {

      writeLog(
        "WATER_LEVEL_UNCHANGED",
        "No additional medicine"
      );
    }
  }

  if (
    eligibleWaterLitres <
    config.minimumWaterChangeL
  ) {

    scheduleNextCheck(now);

    savePersistentData();

    return;
  }

  if (!startDosingTransaction(
    eligibleWaterLitres
  )) {

    if (!runtime.reconciliationRequired) {

      runtime.nextTriggerTime =
        now + RECHECK_SECONDS;

      savePersistentData();
    }

    writeLog(
      "DOSING_NOT_STARTED",
      "Safety or configuration condition"
    );
  }
}

void handleAutomaticDosing() {

  if (
    !config.automaticDosingEnabled ||
    !config.configurationComplete ||
    !config.compatibilityConfirmed ||
    !clockValid ||
    pumpsBusy() ||
    storageFault ||
    runtime.reconciliationRequired
  ) {

    return;
  }

  if (!validateConfiguration()) {

    configurationFault = true;

    config.automaticDosingEnabled = false;

    savePersistentData();

    writeLog(
      "INVALID_CONFIGURATION",
      "Automatic dosing disabled"
    );

    return;
  }

  uint32_t now = currentEpoch();

  if (
    runtime.nextTriggerTime == 0 ||
    runtime.nextStandardTrigger == 0
  ) {

    config.automaticDosingEnabled = false;

    runtime.reconciliationRequired = true;

    savePersistentData();

    return;
  }

  if (now >= runtime.nextTriggerTime) {

    executeScheduledTrigger();
  }
}

// ==========================================================
// 18. WIFI AND HOTSPOT MANAGEMENT
// ==========================================================

void startHotspot() {

  if (hotspotActive) {
    return;
  }

  WiFi.mode(WIFI_AP_STA);

  IPAddress ip(192, 168, 4, 1);
  IPAddress gateway(192, 168, 4, 1);
  IPAddress subnet(255, 255, 255, 0);

  WiFi.softAPConfig(
    ip,
    gateway,
    subnet
  );

bool success = WiFi.softAP(
  config.hotspotSSID,
  config.hotspotPassword
);

Serial.print("Hotspot SSID: ");
Serial.println(config.hotspotSSID);

// Existing hotspot password is retained; never print it on routine boot.

Serial.print("Hotspot IP Address: ");
Serial.println(WiFi.softAPIP());

  hotspotActive = success;

  if (success) {

    writeLog(
      "HOTSPOT_STARTED",
      "SSID=" +
      String(config.hotspotSSID) +
      "; IP=" +
      WiFi.softAPIP().toString()
    );

  } else {

    writeLog(
      "HOTSPOT_START_FAILED",
      "Unable to initialize hotspot"
    );
  }
}

void stopHotspot() {

  if (!hotspotActive) {
    return;
  }

  WiFi.softAPdisconnect(true);

  WiFi.mode(WIFI_STA);

  hotspotActive = false;

  writeLog(
    "HOTSPOT_STOPPED",
    "Router connection available"
  );
}

void startMDNS() {

  if (mdnsStarted) {

    MDNS.close();

    mdnsStarted = false;
  }

  if (MDNS.begin("agridose")) {

    MDNS.addService(
      "http",
      "tcp",
      80
    );

    MDNS.addService(
      "agridose",
      "tcp",
      80
    );

    mdnsStarted = true;

    writeLog(
      "MDNS_STARTED",
      "agridose.local"
    );
  }
}

void beginRouterConnection() {

  if (strlen(config.wifiSSID) == 0) {

    startHotspot();

    return;
  }

  WiFi.mode(
    hotspotActive
    ? WIFI_AP_STA
    : WIFI_STA
  );

  WiFi.begin(
    config.wifiSSID,
    config.wifiPassword
  );

  routerConnecting = true;

  wifiConnectionStartedMS = millis();

  lastWiFiRetryMS = millis();

  writeLog(
    "WIFI_CONNECTION_ATTEMPT",
    "SSID=" +
    String(config.wifiSSID)
  );
}

void initializeWiFi() {

  WiFi.persistent(false);

  WiFi.setAutoReconnect(true);

  WiFi.hostname(
    ("agridose-" + deviceID()).c_str()
  );

  if (strlen(config.wifiSSID) == 0) {

    startHotspot();

    startMDNS();

  } else {

    beginRouterConnection();
  }
}

void handleWiFi() {

  if (WiFi.status() == WL_CONNECTED) {

    String currentIP =
      WiFi.localIP().toString();

    if (!routerConnected) {

      routerConnected = true;
      routerConnecting = false;

      writeLog(
        "WIFI_CONNECTED",
        "SSID=" +
        WiFi.SSID() +
        "; IP=" +
        currentIP
      );

      if (
        previousIPAddress.length() > 0 &&
        previousIPAddress != currentIP
      ) {

        writeLog(
          "IP_ADDRESS_CHANGED",
          "Old=" +
          previousIPAddress +
          "; New=" +
          currentIP
        );
      }

      previousIPAddress = currentIP;

      stopHotspot();

      startMDNS();

      // NTP works only when a time server is reachable.
      configTime(
        0,
        0,
        "pool.ntp.org",
        "time.google.com"
      );
    }

    if (currentIP != previousIPAddress) {

      writeLog(
        "IP_ADDRESS_CHANGED",
        "Old=" +
        previousIPAddress +
        "; New=" +
        currentIP
      );

      previousIPAddress = currentIP;
    }

    return;
  }

  if (routerConnected) {

    routerConnected = false;

    writeLog(
      "WIFI_DISCONNECTED",
      "Router connection lost"
    );

    startHotspot();

    startMDNS();
  }

  if (
    routerConnecting &&
    elapsedMS(
      wifiConnectionStartedMS,
      WIFI_TIMEOUT_MS
    )
  ) {

    routerConnecting = false;

    startHotspot();

    startMDNS();

    writeLog(
      "WIFI_CONNECTION_TIMEOUT",
      "Hotspot fallback active"
    );
  }

  if (
    !routerConnecting &&
    strlen(config.wifiSSID) > 0 &&
    elapsedMS(
      lastWiFiRetryMS,
      WIFI_RETRY_MS
    )
  ) {

    beginRouterConnection();
  }
}

// ==========================================================
// 19. HTTP RESPONSE UTILITIES
// ==========================================================

void sendJSON(
  int status,
  JsonDocument &document
) {

  String response;

  serializeJson(document, response);

  server.sendHeader(
    "Cache-Control",
    "no-store"
  );

  server.send(
    status,
    "application/json",
    response
  );
}

void sendResult(
  int status,
  bool success,
  const String &message
) {

  StaticJsonDocument<384> response;

  response["success"] = success;
  response["message"] = message;

  sendJSON(status, response);
}

bool readJSON(JsonDocument &document) {

  if (!server.hasArg("plain")) {

    sendResult(
      400,
      false,
      "JSON body required"
    );

    return false;
  }

  if (server.arg("plain").length() > 4096) {

    sendResult(
      413,
      false,
      "Request body too large"
    );

    return false;
  }

  DeserializationError error =
    deserializeJson(
      document,
      server.arg("plain")
    );

  if (error || !document.is<JsonObject>()) {

    sendResult(
      400,
      false,
      "Invalid JSON body"
    );

    return false;
  }

  return true;
}

// ==========================================================
// 20. ADMIN AUTHENTICATION
// ==========================================================

bool authenticateAdmin() {

  if (
    loginFailureCount >= 5 &&
    !elapsedMS(
      lastLoginFailureMS,
      60000UL
    )
  ) {

    sendResult(
      429,
      false,
      "Too many attempts. Retry later."
    );

    return false;
  }

  if (loginFailureCount >= 5) {

    loginFailureCount = 0;
  }

  String authorization =
    server.header("Authorization");

  if (!authorization.startsWith("Basic ")) {

    server.sendHeader(
      "WWW-Authenticate",
      "Basic realm=\"AgriDose\""
    );

    sendResult(
      401,
      false,
      "Administrator authentication required"
    );

    return false;
  }

  String encoded =
    authorization.substring(6);

  if (encoded.length() > 256) {

    sendResult(
      401,
      false,
      "Invalid credentials"
    );

    return false;
  }

  const char alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
    "abcdefghijklmnopqrstuvwxyz"
    "0123456789+/";

  String decoded;

  uint32_t value = 0;

  int bits = -8;

  for (
    unsigned int i = 0;
    i < encoded.length();
    i++
  ) {

    char character = encoded[i];

    if (character == '=') {
      break;
    }

    const char *position =
      strchr(alphabet, character);

    if (!position) {

      sendResult(
        401,
        false,
        "Invalid authorization"
      );

      return false;
    }

    value =
      (value << 6) |
      (position - alphabet);

    bits += 6;

    if (bits >= 0) {

      decoded +=
        (char)((value >> bits) & 0xFF);

      bits -= 8;
    }
  }

  int separator = decoded.indexOf(':');

  if (separator < 0) {

    sendResult(
      401,
      false,
      "Invalid credentials"
    );

    return false;
  }

  String username =
    decoded.substring(0, separator);

  String password =
    decoded.substring(separator + 1);

  uint8_t candidateHash[32];

  calculatePasswordHash(
    password,
    config.passwordSalt,
    candidateHash
  );

  bool valid =
    username == config.adminUsername &&
    constantTimeEqual(
      candidateHash,
      config.passwordHash,
      32
    );

  if (!valid) {

    loginFailureCount++;

    lastLoginFailureMS = millis();

    writeLog(
      "LOGIN_FAILED",
      "Client IP=" +
      server.client().remoteIP().toString()
    );

    sendResult(
      401,
      false,
      "Invalid username or password"
    );

    return false;
  }

  loginFailureCount = 0;

  return true;
}

bool requireIdleController() {

  if (pumpsBusy()) {

    sendResult(
      409,
      false,
      "Dosing in progress. Retry after completion."
    );

    return false;
  }

  return true;
}

// ==========================================================
// 21. PUBLIC IP IDENTIFICATION WEBSITE
// ==========================================================

void handleIdentificationWebsite() {

  String ip =
    routerConnected
    ? WiFi.localIP().toString()
    : WiFi.softAPIP().toString();

  String mode =
    routerConnected
    ? "Router Wi-Fi"
    : "Local ESP8266 Hotspot";

  String html;

  html.reserve(3000);

  html =
    "<!DOCTYPE html>"
    "<html lang='en'>"
    "<head>"
    "<meta charset='UTF-8'>"
    "<meta name='viewport' "
    "content='width=device-width,initial-scale=1'>"
    "<title>AgriDose Controller</title>"
    "<style>"
    "*{box-sizing:border-box}"
    "body{margin:0;min-height:100vh;"
    "display:grid;place-items:center;"
    "background:#eef5f2;font-family:Arial,sans-serif;"
    "color:#183c35;padding:20px}"
    ".card{width:100%;max-width:420px;"
    "background:white;border-radius:24px;"
    "padding:35px;text-align:center;"
    "box-shadow:0 15px 50px #163d3520}"
    ".logo{font-size:48px}"
    "h1{margin:12px 0;font-size:28px}"
    ".online{color:#16836b;font-weight:bold}"
    ".ip{background:#edf7f3;padding:20px;"
    "border-radius:14px;font-size:28px;"
    "font-weight:bold;margin:20px 0;"
    "user-select:all}"
    ".muted{color:#667872;font-size:14px;"
    "line-height:1.7}"
    "button{border:0;border-radius:12px;"
    "background:#16836b;color:white;"
    "padding:14px 25px;font-size:16px;"
    "cursor:pointer;width:100%}"
    "</style>"
    "</head>"
    "<body>"
    "<main class='card'>"
    "<div class='logo'>&#128167;</div>"
    "<h1>AgriDose</h1>"
    "<p class='online'>&#9679; Device Online</p>"
    "<p class='muted'>";

  html += mode;

  html +=
    "</p>"
    "<p>Current IP Address</p>"
    "<div class='ip' id='ip'>";

  html += ip;

  html +=
    "</div>"
    "<button onclick='copyIP()'>"
    "Copy IP Address"
    "</button>"
    "<p class='muted'>"
    "Open the AgriDose Android application "
    "and enter this IP address to connect."
    "</p>"
    "<p class='muted'>"
    "Device identification only."
    "</p>"
    "</main>"
    "<script>"
    "function copyIP(){"
    "const e=document.getElementById('ip');"
    "const r=document.createRange();"
    "r.selectNodeContents(e);"
    "const s=window.getSelection();"
    "s.removeAllRanges();s.addRange(r);"
    "try{document.execCommand('copy');}"
    "catch(e){}"
    "}"
    "</script>"
    "</body></html>";

  server.sendHeader(
    "Cache-Control",
    "no-store"
  );

  server.send(
    200,
    "text/html",
    html
  );

  writeLog(
    "WEBSITE_ACCESSED",
    "Client IP=" +
    server.client().remoteIP().toString()
  );
}

// ==========================================================
// 22. LOGIN API
// ==========================================================

void handleLogin() {

  if (!authenticateAdmin()) {
    return;
  }

  writeLog(
    "LOGIN_SUCCESS",
    "Client IP=" +
    server.client().remoteIP().toString()
  );

  StaticJsonDocument<512> response;

  response["success"] = true;

  response["device_id"] = deviceID();

  response["device_name"] =
    "AgriDose Controller";

  response["username"] =
    config.adminUsername;

  response["firmware_version"] = "1.0.0";

  sendJSON(200, response);
}

// ==========================================================
// 23. STATUS API
// ==========================================================

void addMedicineStatus(
  JsonObject object,
  const MedicineConfig &medicine
) {

  object["dose_ml_per_litre"] =
    medicine.dosePerLitre;

  object["remaining_stock_ml"] =
    medicine.stockML;

  object["pump_flow_ml_min"] =
    medicine.pumpFlowMLPerMinute;

  object["expected_daily_consumption_ml"] =
    medicine.expectedDailyConsumptionML;

  object["maximum_daily_dose_ml"] =
    medicine.maximumDailyDoseML;

  object["dispensed_today_ml"] =
    medicine.dispensedTodayML;

  object["last_dispensed_epoch"] =
    medicine.lastDispensedTime;

  float days =
    calculateRemainingDays(medicine);

  if (days < 0) {

    object["estimated_days_remaining"] =
      nullptr;

  } else {

    object["estimated_days_remaining"] =
      days;
  }

  object["low_stock"] =
    medicineLowStock(medicine);

  object["stock_is_estimated"] = true;
}

void handleStatus() {

  if (!authenticateAdmin()) {
    return;
  }

  StaticJsonDocument<3072> response;

  uint32_t now = currentEpoch();

  response["success"] = true;
  response["device_id"] = deviceID();

  response["online"] = true;

  response["connection_mode"] =
    routerConnected
    ? "wifi"
    : "hotspot";

  response["ip_address"] =
    routerConnected
    ? WiFi.localIP().toString()
    : WiFi.softAPIP().toString();

  response["clock_valid"] = clockValid;
  response["current_epoch"] = now;

  response["configured"] =
    config.configurationComplete;

  response["automatic_dosing_enabled"] =
    config.automaticDosingEnabled;

  response["water_measurement_valid"] =
    !sensorError &&
    sensorFailureCount == 0;

  response["water_litres"] =
    waterLitres;

  response["tank_capacity_litres"] =
    tankCapacityLitres;

  response["water_height_cm"] =
    waterHeightCM;

  response["water_percentage"] =
    waterPercentage;

  response["tank_full"] =
    tankIsFull();

  response["last_dispensed_epoch"] =
    runtime.lastDispensedTime;

  response["triggers_today"] =
    runtime.triggersToday;

  response["doses_today"] =
    runtime.dosesToday;

  response["refill_hours"] =
    config.refillHours;

  response["schedule_mode"] =
    runtime.scheduleMode == STANDARD_MODE
    ? "standard"
    : "conditional";

  response["original_trigger_epoch"] =
    runtime.originalTriggerTime;

  response["next_trigger_epoch"] =
    runtime.nextTriggerTime;

  response["next_standard_trigger_epoch"] =
    runtime.nextStandardTrigger;

  response["next_trigger_seconds"] =
    clockValid &&
    runtime.nextTriggerTime > now
    ? runtime.nextTriggerTime - now
    : 0;

  response["pump1_running"] =
    pumpState == PUMP1_RUNNING;

  response["pump2_running"] =
    pumpState == PUMP2_RUNNING;

  response["dosing_in_progress"] =
    pumpsBusy();

  response["sensor_error"] =
    sensorError;

  response["medicine_shortage"] =
    medicineShortage;

  response["storage_error"] =
    storageFault;

  response["configuration_error"] =
    configurationFault;

  response["runtime_limit_error"] =
    runtimeLimitFault;

  response["sd_card_available"] =
    sdAvailable;

  response["reconciliation_required"] =
    runtime.reconciliationRequired;

  response["transaction_pending"] =
    runtime.transactionPending;

  response["pending_vazz_ml"] =
    runtime.pendingVazzML;

  response["pending_acidac_ml"] =
    runtime.pendingAcidacML;

  response["sensor_consecutive_failures"] = sensorFailureCount;
  response["sensor_consecutive_valid_measurements"] = sensorRecoveryCount;
  response["sensor_alarm_confirmed"] = sensorAlarmLatched;
  response["error_led_on"] =
    digitalRead(ERROR_LED) == LED_ON;

  JsonObject vazz =
    response.createNestedObject("vazz");

  JsonObject acidac =
    response.createNestedObject("acidac");

  addMedicineStatus(
    vazz,
    config.vazz
  );

  addMedicineStatus(
    acidac,
    config.acidac
  );

  sendJSON(200, response);
}

// ==========================================================
// 24. ADVANCED SETTINGS - GET
// ==========================================================

void handleGetConfiguration() {

  if (!authenticateAdmin()) {
    return;
  }

  StaticJsonDocument<2048> response;

  response["success"] = true;

  response["tank_shape"] =
    config.tankShape == CYLINDRICAL
    ? "cylindrical"
    : "rectangular";

  response["tank_height_cm"] =
    config.tankHeightCM;

  response["tank_radius_cm"] =
    config.tankRadiusCM;

  response["tank_length_cm"] =
    config.tankLengthCM;

  response["tank_width_cm"] =
    config.tankWidthCM;

  response["sensor_bottom_distance_cm"] =
    config.sensorBottomDistanceCM;

  response["full_threshold_percent"] =
    config.fullThresholdPercent;

  response["minimum_water_change_l"] =
    config.minimumWaterChangeL;

  response["refill_hours"] =
    config.refillHours;

  response["recheck_minutes"] = 30;

  response["wifi_ssid"] =
    config.wifiSSID;

  response["hotspot_ssid"] =
    config.hotspotSSID;

  response["admin_username"] =
    config.adminUsername;

  response["compatibility_confirmed"] =
    config.compatibilityConfirmed;

  response["automatic_dosing_enabled"] =
    config.automaticDosingEnabled;

  JsonObject vazz =
    response.createNestedObject("vazz");

  JsonObject acidac =
    response.createNestedObject("acidac");

  addMedicineStatus(vazz, config.vazz);

  addMedicineStatus(acidac, config.acidac);

  sendJSON(200, response);
}

// ==========================================================
// 25. ADVANCED SETTINGS - UPDATE
// ==========================================================

void updateMedicineSettings(
  MedicineConfig &medicine,
  JsonObjectConst object
) {

  if (object.containsKey("pump_flow_ml_min")) {

    medicine.pumpFlowMLPerMinute =
      object["pump_flow_ml_min"].as<float>();
  }

  if (
    object.containsKey(
      "expected_daily_consumption_ml"
    )
  ) {

    medicine.expectedDailyConsumptionML =
      object[
        "expected_daily_consumption_ml"
      ].as<float>();
  }

  if (
    object.containsKey(
      "maximum_daily_dose_ml"
    )
  ) {

    medicine.maximumDailyDoseML =
      object[
        "maximum_daily_dose_ml"
      ].as<float>();
  }
}

void handleUpdateConfiguration() {

  if (
    !authenticateAdmin() ||
    !requireIdleController()
  ) {

    return;
  }

  StaticJsonDocument<3072> request;

  if (!readJSON(request)) {
    return;
  }

  SystemConfig oldConfig = config;

  if (request.containsKey("tank_shape")) {

    String shape =
      request["tank_shape"].as<String>();

    if (shape == "cylindrical") {

      config.tankShape = CYLINDRICAL;

    } else if (shape == "rectangular") {

      config.tankShape = RECTANGULAR;

    } else {

      sendResult(
        400,
        false,
        "Invalid tank shape"
      );

      return;
    }
  }

  if (request.containsKey("tank_height_cm")) {

    config.tankHeightCM =
      request["tank_height_cm"].as<float>();
  }

  if (request.containsKey("tank_radius_cm")) {

    config.tankRadiusCM =
      request["tank_radius_cm"].as<float>();
  }

  if (request.containsKey("tank_length_cm")) {

    config.tankLengthCM =
      request["tank_length_cm"].as<float>();
  }

  if (request.containsKey("tank_width_cm")) {

    config.tankWidthCM =
      request["tank_width_cm"].as<float>();
  }

  if (
    request.containsKey(
      "sensor_bottom_distance_cm"
    )
  ) {

    config.sensorBottomDistanceCM =
      request[
        "sensor_bottom_distance_cm"
      ].as<float>();
  }

  if (
    request.containsKey(
      "full_threshold_percent"
    )
  ) {

    config.fullThresholdPercent =
      request[
        "full_threshold_percent"
      ].as<float>();
  }

  if (
    request.containsKey(
      "minimum_water_change_l"
    )
  ) {

    config.minimumWaterChangeL =
      request[
        "minimum_water_change_l"
      ].as<float>();
  }

  if (request.containsKey("refill_hours")) {

    int hours =
      request["refill_hours"].as<int>();

    if (hours < 1 || hours > 168) {

      config = oldConfig;

      sendResult(
        400,
        false,
        "Invalid refill interval"
      );

      return;
    }

    config.refillHours = hours;
  }

  if (
    request.containsKey(
      "compatibility_confirmed"
    )
  ) {

    config.compatibilityConfirmed =
      request[
        "compatibility_confirmed"
      ].as<bool>();
  }

  if (request["vazz"].is<JsonObject>()) {

    updateMedicineSettings(
      config.vazz,
      request["vazz"].as<JsonObjectConst>()
    );
  }

  if (request["acidac"].is<JsonObject>()) {

    updateMedicineSettings(
      config.acidac,
      request["acidac"].as<JsonObjectConst>()
    );
  }

  // Allow staged configuration before medicine
  // concentration is entered in the medicine tabs.

  bool dimensionsValid =
    validRange(config.tankHeightCM, 5, 380) &&
    validRange(
      config.sensorBottomDistanceCM,
      config.tankHeightCM + 2,
      400
    ) &&
    validRange(
      config.fullThresholdPercent,
      90,
      100
    ) &&
    validRange(
      config.minimumWaterChangeL,
      0.01f,
      1000
    );

  if (config.tankShape == CYLINDRICAL) {

    dimensionsValid &=
      validRange(
        config.tankRadiusCM,
        1,
        1000
      );

  } else {

    dimensionsValid &=
      validRange(
        config.tankLengthCM,
        1,
        2000
      ) &&
      validRange(
        config.tankWidthCM,
        1,
        2000
      );
  }

  bool calibrationValid =
    validRange(
      config.vazz.pumpFlowMLPerMinute,
      0,
      100000
    ) &&
    validRange(
      config.acidac.pumpFlowMLPerMinute,
      0,
      100000
    ) &&
    validRange(
      config.vazz.expectedDailyConsumptionML,
      0,
      10000000
    ) &&
    validRange(
      config.acidac.expectedDailyConsumptionML,
      0,
      10000000
    ) &&
    validRange(
      config.vazz.maximumDailyDoseML,
      0,
      10000000
    ) &&
    validRange(
      config.acidac.maximumDailyDoseML,
      0,
      10000000
    );

  if (
    !dimensionsValid ||
    !calibrationValid
  ) {

    config = oldConfig;

    sendResult(
      400,
      false,
      "Invalid configuration values"
    );

    return;
  }

  config.configurationComplete =
    validateConfiguration();

  config.automaticDosingEnabled = false;

  configurationFault = false;

  runtimeLimitFault = false;

  updateTankCapacity();

  sensorError = true;
  sensorFailureCount = 0;
  sensorAlarmLatched = false;

  sensorRecoveryCount = 0;

  if (!savePersistentData()) {

    sendResult(
      500,
      false,
      "Configuration storage failed"
    );

    return;
  }

  writeLog(
    "ADVANCED_SETTINGS_UPDATED",
    "Tank capacity L=" +
    String(tankCapacityLitres, 3) +
    "; Refill hours=" +
    String(config.refillHours) +
    "; VAZZ flow=" +
    String(config.vazz.pumpFlowMLPerMinute) +
    "; ACIDAC flow=" +
    String(config.acidac.pumpFlowMLPerMinute)
  );

  sendResult(
    200,
    true,
    "Settings saved. Review and re-enable dosing."
  );
}

// ==========================================================
// 26. MEDICINE CONCENTRATION API
// ==========================================================

void handleMedicineConfiguration(
  MedicineConfig &medicine,
  const String &name
) {

  if (
    !authenticateAdmin() ||
    !requireIdleController()
  ) {

    return;
  }

  StaticJsonDocument<512> request;

  if (!readJSON(request)) {
    return;
  }

  if (
    !request.containsKey(
      "dose_ml_per_litre"
    )
  ) {

    sendResult(
      400,
      false,
      "Medicine concentration required"
    );

    return;
  }

  float concentration =
    request[
      "dose_ml_per_litre"
    ].as<float>();

  if (!validRange(
    concentration,
    0,
    1000
  )) {

    sendResult(
      400,
      false,
      "Invalid medicine concentration"
    );

    return;
  }

  medicine.dosePerLitre = concentration;

  config.automaticDosingEnabled = false;

  config.configurationComplete =
    validateConfiguration();

  if (!savePersistentData()) {

    sendResult(
      500,
      false,
      "Medicine configuration save failed"
    );

    return;
  }

  writeLog(
    name + "_CONCENTRATION_UPDATED",
    "ml/L=" +
    String(concentration, 6)
  );

  sendResult(
    200,
    true,
    "Concentration saved. Review and re-enable dosing."
  );
}

void handleVazzConfiguration() {

  handleMedicineConfiguration(
    config.vazz,
    "VAZZ"
  );
}

void handleAcidacConfiguration() {

  handleMedicineConfiguration(
    config.acidac,
    "ACIDAC"
  );
}

// ==========================================================
// 27. MEDICINE REFILL API
// ==========================================================

void handleMedicineRefill(
  MedicineConfig &medicine,
  const String &name
) {

  if (
    !authenticateAdmin() ||
    !requireIdleController()
  ) {

    return;
  }

  StaticJsonDocument<512> request;

  if (!readJSON(request)) {
    return;
  }

  if (
    !request.containsKey("quantity_ml") ||
    !request.containsKey("mode")
  ) {

    sendResult(
      400,
      false,
      "Quantity and refill mode required"
    );

    return;
  }

  float quantity =
    request["quantity_ml"].as<float>();

  String mode =
    request["mode"].as<String>();

  if (!validRange(
    quantity,
    0,
    10000000
  )) {

    sendResult(
      400,
      false,
      "Invalid refill quantity"
    );

    return;
  }

  float oldStock = medicine.stockML;

  float newStock = oldStock;

  if (mode == "add") {

    newStock += quantity;

  } else if (mode == "replace") {

    newStock = quantity;

  } else {

    sendResult(
      400,
      false,
      "Mode must be add or replace"
    );

    return;
  }

  if (!validRange(
    newStock,
    0,
    10000000
  )) {

    sendResult(
      400,
      false,
      "Stock exceeds supported range"
    );

    return;
  }

  medicine.stockML = newStock;

  if (!savePersistentData()) {

    sendResult(
      500,
      false,
      "Medicine stock save failed"
    );

    return;
  }

  writeLog(
    name + "_STOCK_REFILLED",
    "Mode=" + mode +
    "; Previous ml=" +
    String(oldStock, 3) +
    "; Entered ml=" +
    String(quantity, 3) +
    "; New stock ml=" +
    String(newStock, 3)
  );

  StaticJsonDocument<512> response;

  response["success"] = true;

  response["medicine"] = name;

  response["remaining_stock_ml"] =
    medicine.stockML;

  response["estimated_days_remaining"] =
    calculateRemainingDays(medicine);

  response["low_stock"] =
    medicineLowStock(medicine);

  sendJSON(200, response);
}

void handleVazzRefill() {

  handleMedicineRefill(
    config.vazz,
    "VAZZ"
  );
}

void handleAcidacRefill() {

  handleMedicineRefill(
    config.acidac,
    "ACIDAC"
  );
}

// ==========================================================
// 28. WIFI CONFIGURATION API
// ==========================================================

void handleWiFiConfiguration() {

  if (
    !authenticateAdmin() ||
    !requireIdleController()
  ) {

    return;
  }

  StaticJsonDocument<512> request;

  if (!readJSON(request)) {
    return;
  }

  String ssid =
    request["ssid"] | "";

  String password =
    request["password"] | "";

  if (
    ssid.length() > 32 ||
    password.length() > 64 ||
    (
      password.length() > 0 &&
      password.length() < 8
    )
  ) {

    sendResult(
      400,
      false,
      "Invalid Wi-Fi credentials"
    );

    return;
  }

  copyString(
    config.wifiSSID,
    sizeof(config.wifiSSID),
    ssid
  );

  copyString(
    config.wifiPassword,
    sizeof(config.wifiPassword),
    password
  );

  if (!savePersistentData()) {

    sendResult(
      500,
      false,
      "Wi-Fi settings save failed"
    );

    return;
  }

  writeLog(
    "WIFI_CONFIGURATION_UPDATED",
    "SSID=" + ssid
  );

  sendResult(
    200,
    true,
    "Wi-Fi settings saved. Reconnecting."
  );

  delay(100);

  routerConnected = false;
  routerConnecting = false;

  WiFi.disconnect(false);

  startHotspot();

  if (ssid.length() > 0) {

    beginRouterConnection();

  } else {

    startMDNS();
  }
}

// ==========================================================
// 29. ADMIN PASSWORD CHANGE
// ==========================================================

void handlePasswordChange() {
  if (!authenticateAdmin()) return;
  sendResult(403, false, "Administrator credentials are fixed by firmware");
}

// ==========================================================
// 30. ANDROID CLOCK SYNCHRONIZATION
// ==========================================================

void handleTimeSynchronization() {

  if (
    !authenticateAdmin() ||
    !requireIdleController()
  ) {

    return;
  }

  StaticJsonDocument<512> request;

  if (!readJSON(request)) {
    return;
  }

  uint32_t epoch =
    request["epoch"].as<uint32_t>();

  if (
    epoch < MIN_VALID_EPOCH ||
    epoch > MAX_VALID_EPOCH
  ) {

    sendResult(
      400,
      false,
      "Invalid Unix timestamp"
    );

    return;
  }

  uint32_t previousTime = currentEpoch();

  if (previousTime != 0) {

    int64_t difference =
      (int64_t)epoch - previousTime;

    if (
      difference < -120 ||
      difference > 120
    ) {

      config.automaticDosingEnabled = false;

      runtime.reconciliationRequired = true;

      savePersistentData();
    }
  }

  struct timeval tv;

  tv.tv_sec = epoch;
  tv.tv_usec = 0;

  settimeofday(&tv, nullptr);

  clockValid = true;

  lastClockEpoch = epoch;

  lastClockMillis = millis();

  writeLog(
    "ANDROID_TIME_SYNCHRONIZED",
    "Epoch=" + String(epoch)
  );

  sendResult(
    200,
    true,
    "Controller clock synchronized"
  );
}

// ==========================================================
// 31. AUTOMATIC DOSING ENABLE / DISABLE
// ==========================================================

void handleAutomationControl() {

  if (
    !authenticateAdmin() ||
    !requireIdleController()
  ) {

    return;
  }

  StaticJsonDocument<768> request;

  if (!readJSON(request)) {
    return;
  }

  if (!request["enabled"].is<bool>()) {

    sendResult(
      400,
      false,
      "Enabled boolean required"
    );

    return;
  }

  bool enabled =
    request["enabled"].as<bool>();

  if (!enabled) {

    stopBothPumps();

    config.automaticDosingEnabled = false;

    savePersistentData();

    writeLog(
      "AUTOMATIC_DOSING_DISABLED",
      "Administrator request"
    );

    sendResult(
      200,
      true,
      "Automatic dosing disabled"
    );

    return;
  }

  if (
    !validateConfiguration() ||
    !config.compatibilityConfirmed ||
    sensorError ||
    storageFault ||
    !clockValid ||
    runtime.reconciliationRequired
  ) {

    sendResult(
      409,
      false,
      "Resolve safety conditions before enabling"
    );

    return;
  }

  if (!updateWaterMeasurement()) {

    sendResult(
      409,
      false,
      "Water measurement unavailable"
    );

    return;
  }

  String baselineMode =
    request["baseline_mode"] | "";

  if (
    baselineMode == "untreated_water" &&
    request["confirm_untreated_water"] == true
  ) {

    runtime.baselineEstablished = false;

    runtime.previousWaterLitres = 0;

    writeLog(
      "UNTREATED_WATER_CONFIRMED",
      "Administrator confirmation"
    );

  } else if (
    baselineMode == "existing_water"
  ) {

    runtime.baselineEstablished = true;

    runtime.previousWaterLitres =
      waterLitres;

  } else if (
    baselineMode == "preserve" &&
    runtime.baselineEstablished
  ) {

    // Keep previously established water baseline.

  } else {

    sendResult(
      400,
      false,
      "Valid water baseline mode required"
    );

    return;
  }

  uint32_t now = currentEpoch();

  uint32_t firstTrigger =
    request["first_trigger_epoch"] | now;

  if (
    firstTrigger < now ||
    firstTrigger > MAX_VALID_EPOCH -
      refillIntervalSeconds()
  ) {

    sendResult(
      400,
      false,
      "Invalid first trigger time"
    );

    return;
  }

  runtime.originalTriggerTime =
    firstTrigger;

  runtime.nextStandardTrigger =
    firstTrigger;

  runtime.nextTriggerTime =
    firstTrigger;

  runtime.scheduleMode =
    STANDARD_MODE;

  config.configurationComplete = true;

  config.automaticDosingEnabled = true;

  configurationFault = false;

  runtimeLimitFault = false;

  if (!savePersistentData()) {

    config.automaticDosingEnabled = false;

    sendResult(
      500,
      false,
      "Automation state save failed"
    );

    return;
  }

  writeLog(
    "AUTOMATIC_DOSING_ENABLED",
    "First trigger=" +
    String(firstTrigger) +
    "; Baseline mode=" +
    baselineMode
  );

  sendResult(
    200,
    true,
    "Automatic dosing enabled"
  );
}

// ==========================================================
// 32. INTERRUPTED DOSING RECOVERY
// ==========================================================

void handleReconciliation() {

  if (
    !authenticateAdmin() ||
    !requireIdleController()
  ) {

    return;
  }

  StaticJsonDocument<1024> request;

  if (!readJSON(request)) {
    return;
  }

  if (
    request["confirm_manual_review"] != true ||
    request["confirm_water_safe"] != true
  ) {

    sendResult(
      400,
      false,
      "Manual review and water safety confirmation required"
    );

    return;
  }

  if (
    !request.containsKey("vazz_stock_ml") ||
    !request.containsKey("acidac_stock_ml") ||
    !request.containsKey("vazz_dispensed_today_ml") ||
    !request.containsKey("acidac_dispensed_today_ml")
  ) {

    sendResult(
      400,
      false,
      "Corrected stock and daily totals required"
    );

    return;
  }

  float vazzStock =
    request["vazz_stock_ml"].as<float>();

  float acidacStock =
    request["acidac_stock_ml"].as<float>();

  float vazzToday =
    request[
      "vazz_dispensed_today_ml"
    ].as<float>();

  float acidacToday =
    request[
      "acidac_dispensed_today_ml"
    ].as<float>();

  if (
    !validRange(vazzStock, 0, 10000000) ||
    !validRange(acidacStock, 0, 10000000) ||
    !validRange(vazzToday, 0, 10000000) ||
    !validRange(acidacToday, 0, 10000000)
  ) {

    sendResult(
      400,
      false,
      "Invalid reconciliation quantities"
    );

    return;
  }

  if (!updateWaterMeasurement()) {

    sendResult(
      409,
      false,
      "Valid water measurement required"
    );

    return;
  }

  config.vazz.stockML = vazzStock;
  config.acidac.stockML = acidacStock;

  config.vazz.dispensedTodayML =
    vazzToday;

  config.acidac.dispensedTodayML =
    acidacToday;

  runtime.transactionPending = false;

  runtime.reconciliationRequired = false;

  runtime.pendingVazzML = 0;
  runtime.pendingAcidacML = 0;

  runtime.pendingWaterLitres = 0;

  runtime.previousWaterLitres =
    waterLitres;

  runtime.baselineEstablished = true;

  config.automaticDosingEnabled = false;

  runtimeLimitFault = false;

  medicineShortage = false;

  if (!savePersistentData()) {

    sendResult(
      500,
      false,
      "Recovery state save failed"
    );

    return;
  }

  writeLog(
    "MANUAL_RECONCILIATION_COMPLETED",
    "VAZZ stock=" +
    String(vazzStock, 3) +
    "; ACIDAC stock=" +
    String(acidacStock, 3) +
    "; VAZZ today=" +
    String(vazzToday, 3) +
    "; ACIDAC today=" +
    String(acidacToday, 3)
  );

  updateErrorLED();

  sendResult(
    200,
    true,
    "Recovery completed. Re-enable dosing manually."
  );
}

// ==========================================================
// 33. ALERTS API
// ==========================================================

void handleAlerts() {

  if (!authenticateAdmin()) {
    return;
  }

  StaticJsonDocument<2048> response;

  response["success"] = true;

  JsonArray alerts =
    response.createNestedArray("alerts");

  if (sensorError) {

    JsonObject alert =
      alerts.createNestedObject();

    alert["code"] = "SENSOR_ERROR";

    alert["severity"] = "critical";

    alert["message"] =
      "Ultrasonic sensor unavailable. Dosing stopped.";
  }

  if (medicineShortage) {

    JsonObject alert =
      alerts.createNestedObject();

    alert["code"] = "MEDICINE_SHORTAGE";

    alert["severity"] = "critical";

    alert["message"] =
      "Insufficient medicine. Both pumps blocked.";
  }

  if (medicineLowStock(config.vazz)) {

    JsonObject alert =
      alerts.createNestedObject();

    alert["code"] = "VAZZ_LOW_STOCK";

    alert["severity"] = "warning";

    alert["days_remaining"] =
      calculateRemainingDays(config.vazz);

    alert["message"] =
      "VAZZ may last approximately " +
      String(
        calculateRemainingDays(config.vazz),
        1
      ) +
      " days.";
  }

  if (medicineLowStock(config.acidac)) {

    JsonObject alert =
      alerts.createNestedObject();

    alert["code"] = "ACIDAC_LOW_STOCK";

    alert["severity"] = "warning";

    alert["days_remaining"] =
      calculateRemainingDays(config.acidac);

    alert["message"] =
      "ACIDAC may last approximately " +
      String(
        calculateRemainingDays(config.acidac),
        1
      ) +
      " days.";
  }

  if (storageFault) {

    JsonObject alert =
      alerts.createNestedObject();

    alert["code"] = "STORAGE_ERROR";

    alert["severity"] = "critical";

    alert["message"] =
      "Storage fault. Automatic dosing blocked.";
  }

  if (!clockValid) {

    JsonObject alert =
      alerts.createNestedObject();

    alert["code"] = "CLOCK_NOT_SYNCHRONIZED";

    alert["severity"] = "warning";

    alert["message"] =
      "Synchronize time using Android application.";
  }

  if (runtime.reconciliationRequired) {

    JsonObject alert =
      alerts.createNestedObject();

    alert["code"] = "MANUAL_REVIEW_REQUIRED";

    alert["severity"] = "critical";

    alert["message"] =
      "Interrupted dosing or clock change requires review.";
  }

  if (runtimeLimitFault) {

    JsonObject alert =
      alerts.createNestedObject();

    alert["code"] = "DOSING_LIMIT_REACHED";

    alert["severity"] = "critical";

    alert["message"] =
      "Pump runtime or daily medicine limit exceeded.";
  }

  if (!config.configurationComplete) {

    JsonObject alert =
      alerts.createNestedObject();

    alert["code"] = "CONFIGURATION_REQUIRED";

    alert["severity"] = "warning";

    alert["message"] =
      "Complete advanced settings and medicine settings.";
  }

  sendJSON(200, response);
}

// ==========================================================
// 34. LOG FILE LIST API
// ==========================================================

void handleLogList() {

  if (
    !authenticateAdmin() ||
    !requireIdleController()
  ) {

    return;
  }

  if (!sdAvailable) {

    sendResult(
      503,
      false,
      "SD card unavailable"
    );

    return;
  }

  uint32_t offset = 0;

  if (server.hasArg("offset")) {

    offset =
      server.arg("offset").toInt();
  }

  File directory = SD.open("/logs");

  if (!directory || !directory.isDirectory()) {

    sendResult(
      500,
      false,
      "Log directory unavailable"
    );

    return;
  }

  StaticJsonDocument<4096> response;

  response["success"] = true;

  JsonArray files =
    response.createNestedArray("files");

  uint32_t index = 0;
  uint32_t count = 0;

  bool more = false;

  File file = directory.openNextFile();

  while (file) {

    if (!file.isDirectory()) {

      if (index >= offset) {

        if (count >= 20) {

          more = true;

          file.close();

          break;
        }

        String name = file.name();

        int slash = name.lastIndexOf('/');

        if (slash >= 0) {

          name = name.substring(slash + 1);
        }

        JsonObject item =
          files.createNestedObject();

        item["name"] = name;
        item["size"] = file.size();

        count++;
      }

      index++;
    }

    file.close();

    yield();

    file = directory.openNextFile();
  }

  directory.close();

  response["has_more"] = more;

  response["next_offset"] =
    offset + count;

  sendJSON(200, response);
}

// ==========================================================
// 35. LOG SYNCHRONIZATION AND DOWNLOAD
// ==========================================================

bool validLogFilename(const String &name) {

  if (
    name.length() == 0 ||
    name.length() > 40 ||
    !name.endsWith(".csv")
  ) {

    return false;
  }

  for (
    unsigned int i = 0;
    i < name.length();
    i++
  ) {

    char c = name[i];

    if (
      !isalnum((unsigned char)c) &&
      c != '_' &&
      c != '-' &&
      c != '.'
    ) {

      return false;
    }
  }

  return name.indexOf("..") < 0;
}

void handleLogDownload() {

  if (
    !authenticateAdmin() ||
    !requireIdleController()
  ) {

    return;
  }

  if (!sdAvailable) {

    sendResult(
      503,
      false,
      "SD card unavailable"
    );

    return;
  }

  String name = server.arg("file");

  if (!validLogFilename(name)) {

    sendResult(
      400,
      false,
      "Invalid log filename"
    );

    return;
  }

  String path =
    "/logs/" + name;

  File file = SD.open(
    path.c_str(),
    FILE_READ
  );

  if (!file) {

    sendResult(
      404,
      false,
      "Log file not found"
    );

    return;
  }

  uint32_t offset = 0;

  if (server.hasArg("offset")) {

    offset =
      server.arg("offset").toInt();
  }

  uint32_t fileSize = file.size();

  if (offset > fileSize) {

    file.close();

    sendResult(
      416,
      false,
      "Invalid log offset"
    );

    return;
  }

  if (!file.seek(offset)) {

    file.close();

    sendResult(
      500,
      false,
      "Unable to seek log file"
    );

    return;
  }

  char buffer[LOG_CHUNK_SIZE + 1];

  size_t bytesRead = file.read(
    (uint8_t *)buffer,
    LOG_CHUNK_SIZE
  );

  buffer[bytesRead] = '\0';

  file.close();

  StaticJsonDocument<3072> response;

  response["success"] = true;

  response["filename"] = name;

  response["offset"] = offset;

  response["bytes_read"] = bytesRead;

  response["next_offset"] =
    offset + bytesRead;

  response["file_size"] = fileSize;

  response["completed"] =
    offset + bytesRead >= fileSize;

  response["data"] = buffer;

  sendJSON(200, response);
}

void handleLogSyncCompleted() {

  if (!authenticateAdmin()) {
    return;
  }

  writeLog(
    "ANDROID_LOG_SYNC_COMPLETED",
    "Client IP=" +
    server.client().remoteIP().toString()
  );

  sendResult(
    200,
    true,
    "Log synchronization recorded"
  );
}

// ==========================================================
// 36. SCHEDULE TRIGGER ADJUSTMENT (TESTING)
// ==========================================================

void handleScheduleTriggerAdjustment() {
  if (!authenticateAdmin() || !requireIdleController()) {
    return;
  }

  if (runtime.reconciliationRequired || runtime.transactionPending) {
    sendResult(
      409,
      false,
      "Resolve interrupted dosing reconciliation before adjusting schedule"
    );
    return;
  }

  uint32_t now = currentEpoch();
  if (now == 0) {
    sendResult(409, false, "Synchronize the controller clock first");
    return;
  }

  StaticJsonDocument<512> request;
  if (!readJSON(request)) {
    return;
  }

  bool hasOffset = request.containsKey("offset_minutes");
  bool hasExplicitEpoch = request.containsKey("trigger_epoch");

  if (hasOffset == hasExplicitEpoch) {
    sendResult(
      400,
      false,
      "Provide exactly one of offset_minutes or trigger_epoch"
    );
    return;
  }

  int32_t offsetMinutes = 0;
  uint32_t adjustedTriggerEpoch = 0;

  if (hasOffset) {
    if (!request["offset_minutes"].is<int>() &&
        !request["offset_minutes"].is<long>()) {
      sendResult(400, false, "offset_minutes must be an integer");
      return;
    }

    offsetMinutes = request["offset_minutes"].as<int32_t>();
    if (offsetMinutes < 0 || offsetMinutes > 10080) {
      sendResult(400, false, "offset_minutes must be between 0 and 10080");
      return;
    }

    uint32_t offsetSeconds =
      (uint32_t)offsetMinutes * 60UL;

    if (offsetSeconds > now - MIN_VALID_EPOCH) {
      sendResult(400, false, "Adjusted trigger is outside the valid time range");
      return;
    }

    adjustedTriggerEpoch = now - offsetSeconds;
  } else {
    if (!request["trigger_epoch"].is<uint32_t>() &&
        !request["trigger_epoch"].is<unsigned long>()) {
      sendResult(400, false, "trigger_epoch must be a Unix timestamp");
      return;
    }

    adjustedTriggerEpoch = request["trigger_epoch"].as<uint32_t>();
    if (adjustedTriggerEpoch < MIN_VALID_EPOCH ||
        adjustedTriggerEpoch > MAX_VALID_EPOCH) {
      sendResult(400, false, "trigger_epoch is outside the valid time range");
      return;
    }
  }

  uint32_t interval = refillIntervalSeconds();
  if (interval == 0 ||
      adjustedTriggerEpoch > MAX_VALID_EPOCH - interval) {
    sendResult(400, false, "Invalid refill interval or trigger time");
    return;
  }

  uint32_t nextStandardEpoch =
    adjustedTriggerEpoch + interval;

  bool immediatelyOverdue = nextStandardEpoch <= now;
  bool explicitlyConfirmed =
    request["confirm_overdue"] | false;

  if (immediatelyOverdue && !explicitlyConfirmed) {
    sendResult(
      409,
      false,
      "Adjusted schedule is immediately overdue; explicit confirmation required"
    );
    return;
  }

  uint32_t previousOriginal = runtime.originalTriggerTime;
  uint32_t previousStandard = runtime.nextStandardTrigger;
  uint32_t previousOperational = runtime.nextTriggerTime;
  uint8_t previousMode = runtime.scheduleMode;

  runtime.originalTriggerTime = adjustedTriggerEpoch;
  runtime.nextStandardTrigger = nextStandardEpoch;

  if (previousMode == CONDITIONAL_MODE) {
    // Keep partial-tank monitoring active and preserve the treatment baseline.
    recalculateConditionalSchedule(now);
  } else {
    runtime.scheduleMode = STANDARD_MODE;
    runtime.nextTriggerTime = runtime.nextStandardTrigger;
  }

  if (immediatelyOverdue) {
    // The explicit confirmation permits storing the test schedule, but does
    // not permit an automatic pump start from this API request.
    config.automaticDosingEnabled = false;
  }

  if (!savePersistentData()) {
    runtime.originalTriggerTime = previousOriginal;
    runtime.nextStandardTrigger = previousStandard;
    runtime.nextTriggerTime = previousOperational;
    runtime.scheduleMode = previousMode;
    sendResult(500, false, "Schedule adjustment could not be saved");
    return;
  }

  writeLog(
    "SCHEDULE_TRIGGER_ADJUSTED",
    "Previous original=" + String(previousOriginal) +
    "; Adjusted trigger=" + String(adjustedTriggerEpoch) +
    "; Previous standard=" + String(previousStandard) +
    "; Next standard=" + String(runtime.nextStandardTrigger) +
    "; Next operational=" + String(runtime.nextTriggerTime)
  );

  StaticJsonDocument<768> response;
  response["success"] = true;
  response["message"] = immediatelyOverdue
    ? "Schedule saved. Automatic dosing remains disabled because the adjusted trigger was overdue."
    : "Schedule trigger adjusted";
  response["original_trigger_epoch"] = runtime.originalTriggerTime;
  response["next_standard_trigger_epoch"] = runtime.nextStandardTrigger;
  response["next_trigger_epoch"] = runtime.nextTriggerTime;
  response["automatic_dosing_enabled"] = config.automaticDosingEnabled;
  sendJSON(200, response);
}

// ==========================================================
// 36. EMERGENCY STOP API
// ==========================================================

void handleEmergencyStop() {

  if (!authenticateAdmin()) {
    return;
  }

  config.automaticDosingEnabled = false;

  abortDosing(
    "Administrator emergency stop"
  );

  savePersistentData();

  sendResult(
    200,
    true,
    "Both pumps stopped"
  );
}

// ==========================================================
// 37. REGISTER HTTP ENDPOINTS
// ==========================================================
void initializeWebServer() {

  server.collectHeaders("Authorization");

  // Public website: identification only.

  server.on(
    "/",
    HTTP_GET,
    handleIdentificationWebsite
  );

  // Administrator authentication.

  server.on(
    "/api/login",
    HTTP_POST,
    handleLogin
  );
  server.on(
    "/api/admin/password",
    HTTP_POST,
    handlePasswordChange
  );

  // Dashboard.

  server.on(
    "/api/status",
    HTTP_GET,
    handleStatus
  );

  server.on(
    "/api/alerts",
    HTTP_GET,
    handleAlerts
  );

  server.on(
    "/api/errors",
    HTTP_GET,
    handleAlerts
  );

  // Advanced settings.

  server.on(
    "/api/config",
    HTTP_GET,
    handleGetConfiguration
  );

  server.on(
    "/api/config",
    HTTP_POST,
    handleUpdateConfiguration
  );

  // VAZZ medicine tab.

  server.on(
    "/api/medicine/vazz",
    HTTP_POST,
    handleVazzConfiguration
  );

  server.on(
    "/api/medicine/vazz/refill",
    HTTP_POST,
    handleVazzRefill
  );

  // ACIDAC medicine tab.

  server.on(
    "/api/medicine/acidac",
    HTTP_POST,
    handleAcidacConfiguration
  );

  server.on(
    "/api/medicine/acidac/refill",
    HTTP_POST,
    handleAcidacRefill
  );

  // Network and clock configuration.

  server.on(
    "/api/wifi",
    HTTP_POST,
    handleWiFiConfiguration
  );

  server.on(
    "/api/time",
    HTTP_POST,
    handleTimeSynchronization
  );

  // Automation control.

  server.on(
    "/api/automation",
    HTTP_POST,
    handleAutomationControl
  );

  server.on(
    "/api/pump/stop",
    HTTP_POST,
    handleEmergencyStop
  );

  server.on(
    "/api/recovery",
    HTTP_POST,
    handleReconciliation
  );

  // SD card logs.

  server.on(
    "/api/logs",
    HTTP_GET,
    handleLogList
  );

  server.on(
    "/api/logs/download",
    HTTP_GET,
    handleLogDownload
  );

  server.on(
    "/api/logs/sync-completed",
    HTTP_POST,
    handleLogSyncCompleted
  );

  server.on(
    "/api/schedule/adjust-trigger",
    HTTP_POST,
    handleScheduleTriggerAdjustment
  );

  server.onNotFound([]() {

    sendResult(
      404,
      false,
      "Endpoint not found"
    );
  });

  server.begin();

  writeLog(
    "HTTP_SERVER_STARTED",
    "Port 80"
  );
}

// ==========================================================
// 38. HARDWARE INITIALIZATION
// ==========================================================

void initializeRelayOutputs() {
  Serial.println("RELAY_INITIALIZATION_STARTED");

  // Set the output latch HIGH before selecting OUTPUT mode, then write HIGH
  // again after pinMode. HIGH is the confirmed relay-OFF level. GPIO2 may
  // still be HIGH during ROM boot, which is also the safe OFF level here.
  digitalWrite(RELAY_PUMP1, RELAY_OFF);
  digitalWrite(RELAY_PUMP2, RELAY_OFF);

  pinMode(RELAY_PUMP1, OUTPUT);
  pinMode(RELAY_PUMP2, OUTPUT);

  digitalWrite(RELAY_PUMP1, RELAY_OFF);
  digitalWrite(RELAY_PUMP2, RELAY_OFF);

  pump1CommandedOn = false;
  pump2CommandedOn = false;
  pumpState = PUMP_IDLE;

  Serial.println("PUMP1_COMMAND=OFF");
  Serial.println("PUMP2_COMMAND=OFF");
  Serial.println(String("GPIO16_OUTPUT=") + digitalRead(RELAY_PUMP1));
  Serial.println(String("GPIO2_OUTPUT=") + digitalRead(RELAY_PUMP2));
  Serial.println("PUMP_STATE=IDLE");
}

void initializeHardware() {

  digitalWrite(TRIG_PIN, LOW);

  pinMode(TRIG_PIN, OUTPUT);
  pinMode(ECHO_PIN, INPUT);

  digitalWrite(ERROR_LED, LED_OFF);

  pinMode(ERROR_LED, OUTPUT);

  pinMode(SD_CS, OUTPUT);

  digitalWrite(SD_CS, HIGH);
}

// ==========================================================
// 39. POWER FAILURE RECOVERY
// ==========================================================

void recoverSystemState() {

  stopBothPumps();

  if (
    runtime.transactionPending ||
    runtime.reconciliationRequired
  ) {

    config.automaticDosingEnabled = false;

    runtime.reconciliationRequired = true;

    savePersistentData();

    writeLog(
      "INTERRUPTED_DOSING_DETECTED",
      "Manual reconciliation required"
    );

  } else {

    writeLog(
      "SYSTEM_STATE_RESTORED",
      "Configuration, stock and schedule restored"
    );
  }

  // No dosing occurs until the clock is synchronized.
  // Missed schedules are not replayed individually.

  clockValid = false;

  sensorError = true;
  sensorFailureCount = 0;
  sensorAlarmLatched = false;

  sensorRecoveryCount = 0;

  updateErrorLED();
}

// ==========================================================
// 40. SETUP
// ==========================================================

void setup() {
  Serial.begin(115200);
  initializeRelayOutputs();
  initializeHardware();

  Serial.print("Reset Reason: ");
Serial.println(ESP.getResetReason());

  delay(100);

  Serial.println();
  Serial.println("======================================");
  Serial.println(" SMART DUAL MEDICINE DOSING SYSTEM");
  Serial.println("======================================");

  Serial.println("Controller: ESP8266 NodeMCU");

  Serial.println("Pump 1: VAZZ");
  Serial.println("Pump 2: ACIDAC");

  Serial.println(
    "Device ID: " + deviceID()
  );

  // Migrate saved credentials to fixed firmware presets without clearing stock or settings.
  loadPersistentData();
  enforcePresetCredentials();

  initializeSD();

  updateTankCapacity();

  recoverSystemState();

  initializeWiFi();

  initializeWebServer();

  writeLog(
    "SYSTEM_STARTED",
    "Firmware version 1.1.0"
  );

  Serial.println();
  Serial.println("System initialization complete.");

  Serial.println(
    "Hotspot SSID: " +
    String(config.hotspotSSID)
  );

  Serial.println(
    "Hotspot address: 192.168.4.1"
  );

  Serial.println(
    "Local hostname: agridose.local"
  );

  Serial.println(
    "Waiting for valid sensor and clock."
  );

  initialBoot = false;
}

// ==========================================================
// 41. MAIN LOOP
// ==========================================================

void loop() {
  handlePumpOperation();

  // Keep safety, networking, and the emergency-stop endpoint serviced while
  // either pump is running.  Sensor reads are skipped close to a pump
  // deadline because the filtered HC-SR04 sample can take about 300 ms.
  if (!pumpsBusy()) {
    handleSensorMonitoring();
  } else {
    int32_t remaining = (int32_t)(pumpDeadlineMS - millis());
    if (remaining > 600 || pumpState == PUMP_WAITING) {
      handleSensorMonitoring();
    }
  }

  handleClock();
  handleWiFi();
  if (!pumpsBusy()) handleAutomaticDosing();
  server.handleClient();
  if (mdnsStarted) MDNS.update();
  updateErrorLED();
  reportRelayDiagnostics(false);
  yield();
}

#line 1 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\AgriDose_Complete_V11_ActiveLow.ino"
/************************************************************
 * SMART DUAL MEDICINE DOSING SYSTEM
 * ----------------------------------------------------------
 * Controller : ESP8266 NodeMCU
 * Sensor     : HC-SR04 Ultrasonic Sensor
 * Pump 1     : VAZZ
 * Pump 2     : ACIDAC
 * Storage    : EEPROM + 8GB MicroSD
 * Interface  : Android Application
 * Website    : IP Address Identification Only
 *
 * REQUIRED LIBRARIES:
 * 1. ESP8266 Arduino Board Package
 * 2. ArduinoJson 6.x
 *
 * IMPORTANT SAFETY REQUIREMENTS:
 * - D4/GPIO2 is HIGH during boot. Verify relay input polarity. An external hardware
 *   interlock is REQUIRED to prevent Pump 2 activation.
 * - Use a voltage divider on the HC-SR04 ECHO pin.
 * - Confirm both medicines are compatible and prescribed
 *   concentrations and daily limits are approved.
 * - Stock quantities are estimates based on pump runtime.
 * - Ultrasonic measurements cannot distinguish simultaneous
 *   water consumption and refilling.
 * - After power failure, a trusted clock is required.
 * - Interrupted dosing requires administrator reconciliation.
 *
 * VALIDATION STATUS:
 * This firmware is a reference implementation.
 * It has not been compiled or tested on physical hardware.
 * Do not connect medicine pumps until bench testing is complete.
 ************************************************************/

#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266mDNS.h>
#include <EEPROM.h>
#include <SPI.h>
#include <SD.h>
#include <ArduinoJson.h>
#include <time.h>
#include <math.h>
#include <stddef.h>
#include <bearssl/bearssl.h>

extern "C" {
  #include "user_interface.h"
}

// ==========================================================
// 1. PIN CONFIGURATION
// ==========================================================

#define RELAY_PUMP1     D0
#define RELAY_PUMP2     D4

#define TRIG_PIN        D1
#define ECHO_PIN        D2
#define ERROR_LED       D3

#define SD_SCK          D5
#define SD_MISO         D6
#define SD_MOSI         D7
#define SD_CS           D8

#define RELAY_ON        LOW   // Active-LOW relay inputs
#define RELAY_OFF       HIGH

#define LED_ON          HIGH
#define LED_OFF         LOW  // Active-HIGH LED wiring required

// ==========================================================
// 2. SYSTEM CONSTANTS
// ==========================================================

#define PRESET_ADMIN_USER "admin"
#define PRESET_ADMIN_PASSWORD "AgriDose@123"
#define PRESET_AP_SSID "AgriDose"
#define PRESET_AP_PASSWORD "AgriDose@456"

#define EEPROM_SIZE              4096
#define CONFIG_MAGIC             0x41475249UL
#define CONFIG_VERSION           1

#define DEFAULT_REFILL_HOURS      24
#define RECHECK_SECONDS          1800UL
#define LOW_STOCK_DAYS           4.0f

#define SENSOR_INTERVAL_MS       5000UL
#define WIFI_RETRY_MS            60000UL
#define WIFI_TIMEOUT_MS          15000UL

#define MAX_PUMP_RUNTIME_MS      300000UL
#define PUMP_GAP_MS              2000UL

#define SENSOR_FAILURE_LIMIT     5
#define SENSOR_RECOVERY_LIMIT    3

#define MIN_VALID_EPOCH          1704067200UL
#define MAX_VALID_EPOCH          2147483647UL

#define LOG_CHUNK_SIZE           1024
#define MAX_LOG_FILE_SIZE        1048576UL

#define PI_VALUE                 3.14159265358979323846

// ==========================================================
// 3. DATA STRUCTURES
// ==========================================================

enum TankShape {
  CYLINDRICAL = 0,
  RECTANGULAR = 1
};

enum PumpState {
  PUMP_IDLE = 0,
  PUMP1_RUNNING,
  PUMP_WAITING,
  PUMP2_RUNNING
};

enum ScheduleMode {
  STANDARD_MODE = 0,
  CONDITIONAL_MODE = 1
};

struct MedicineConfig {

  float dosePerLitre;

  float stockML;

  float pumpFlowMLPerMinute;

  float expectedDailyConsumptionML;

  float maximumDailyDoseML;

  float dispensedTodayML;

  uint32_t lastDispensedTime;
};

struct SystemConfig {

  uint32_t magic;
  uint16_t version;

  char wifiSSID[33];
  char wifiPassword[65];

  char adminUsername[33];

  uint8_t passwordSalt[16];
  uint8_t passwordHash[32];

  char hotspotSSID[33];
  char hotspotPassword[65];

  uint8_t tankShape;

  float tankHeightCM;
  float tankRadiusCM;
  float tankLengthCM;
  float tankWidthCM;

  float sensorBottomDistanceCM;

  float fullThresholdPercent;
  float minimumWaterChangeL;

  uint16_t refillHours;

  MedicineConfig vazz;
  MedicineConfig acidac;

  bool configurationComplete;
  bool automaticDosingEnabled;
  bool compatibilityConfirmed;
};

struct RuntimeData {

  uint32_t originalTriggerTime;
  uint32_t nextStandardTrigger;
  uint32_t nextTriggerTime;

  uint32_t lastDispensedTime;

  uint32_t currentDay;
  uint32_t triggersToday;
  uint32_t dosesToday;

  uint8_t scheduleMode;

  float previousWaterLitres;
  float pendingWaterLitres;

  bool baselineEstablished;
  bool transactionPending;
  bool reconciliationRequired;

  float pendingVazzML;
  float pendingAcidacML;

  uint32_t transactionID;
};

struct PersistentData {

  SystemConfig config;
  RuntimeData runtime;

  uint32_t checksum;
};

// Keep every custom type used by a function signature above the explicit
// declarations below.  This prevents the Arduino preprocessor from emitting
// an invalid readStateBackup() prototype before StateBackup is known.
struct StateBackup {
  uint32_t generation;
  PersistentData payload;
  uint32_t crc;
};

static_assert(
  sizeof(PersistentData) <= EEPROM_SIZE,
  "EEPROM storage is too small"
);

// ==========================================================
// 4. GLOBAL VARIABLES
// ==========================================================

PersistentData data;

SystemConfig &config = data.config;
RuntimeData &runtime = data.runtime;

ESP8266WebServer server(80);

PumpState pumpState = PUMP_IDLE;

bool sdAvailable = false;
bool storageFault = false;

bool sensorError = true;
bool sensorAlarmLatched = false;
bool medicineShortage = false;

bool clockValid = false;
bool hotspotActive = false;
bool mdnsStarted = false;

bool routerConnecting = false;
bool routerConnected = false;

bool configurationFault = false;
bool runtimeLimitFault = false;

uint8_t sensorFailureCount = 0;
uint8_t sensorRecoveryCount = 0;

float waterHeightCM = 0;
float waterLitres = 0;
float tankCapacityLitres = 0;
float waterPercentage = 0;

float plannedVazzML = 0;
float plannedAcidacML = 0;

uint32_t pump1RuntimeMS = 0;
uint32_t pump2RuntimeMS = 0;

uint32_t pumpStartedMS = 0;
uint32_t pumpDeadlineMS = 0;

uint32_t lastSensorReadMS = 0;
uint32_t lastWiFiRetryMS = 0;
uint32_t wifiConnectionStartedMS = 0;

uint32_t lastLoginFailureMS = 0;
uint8_t loginFailureCount = 0;

uint32_t lastClockEpoch = 0;
uint32_t lastClockMillis = 0;

String previousIPAddress = "";
String activeLogFile = "";

bool initialBoot = true;

// ==========================================================
// 5. BASIC UTILITIES
// ==========================================================

bool elapsedMS(
  uint32_t start,
  uint32_t duration
) {
  return (uint32_t)(millis() - start) >= duration;
}

bool deadlineReached(uint32_t deadline) {

  return (int32_t)(millis() - deadline) >= 0;
}

bool validNumber(float value) {

  return isfinite(value);
}

bool validRange(
  float value,
  float minimum,
  float maximum
) {

  return validNumber(value) &&
         value >= minimum &&
         value <= maximum;
}

uint32_t currentEpoch() {

  time_t now = time(nullptr);

  if (
    now < MIN_VALID_EPOCH ||
    now > MAX_VALID_EPOCH
  ) {
    return 0;
  }

  return (uint32_t)now;
}

uint32_t localDayNumber(uint32_t epoch) {

  // Indian Standard Time: UTC + 5:30
  return (epoch + 19800UL) / 86400UL;
}

String timestampString() {

  uint32_t epoch = currentEpoch();

  if (epoch == 0) {

    return "UPTIME_" + String(millis() / 1000);
  }

  time_t localTime = epoch + 19800UL;

  struct tm result;

  gmtime_r(&localTime, &result);

  char buffer[32];

  strftime(
    buffer,
    sizeof(buffer),
    "%Y-%m-%d %H:%M:%S",
    &result
  );

  return String(buffer);
}

String dateString() {

  uint32_t epoch = currentEpoch();

  if (epoch == 0) {
    return "UNSYNCED";
  }

  time_t localTime = epoch + 19800UL;

  struct tm result;

  gmtime_r(&localTime, &result);

  char buffer[16];

  strftime(
    buffer,
    sizeof(buffer),
    "%Y%m%d",
    &result
  );

  return String(buffer);
}

void copyString(
  char *destination,
  size_t size,
  const String &source
) {

  if (size == 0) {
    return;
  }

  memset(destination, 0, size);

  source.toCharArray(destination, size);
}

String deviceID() {

  return String(ESP.getChipId(), HEX);
}

// ==========================================================
// 6. PASSWORD HASHING
// ==========================================================

void calculatePasswordHash(
  const String &password,
  const uint8_t *salt,
  uint8_t *output
) {

  br_sha256_context context;

  br_sha256_init(&context);

  br_sha256_update(
    &context,
    salt,
    16
  );

  br_sha256_update(
    &context,
    password.c_str(),
    password.length()
  );

  br_sha256_out(&context, output);

  // Iterated hashing to increase password guessing cost.
  // This is not a replacement for TLS or a dedicated KDF.

  for (uint16_t i = 0; i < 4096; i++) {

    br_sha256_init(&context);

    br_sha256_update(
      &context,
      output,
      32
    );

    br_sha256_update(
      &context,
      salt,
      16
    );

    br_sha256_out(&context, output);

    if (i % 256 == 0) {
      yield();
    }
  }
}

bool constantTimeEqual(
  const uint8_t *first,
  const uint8_t *second,
  size_t length
) {

  uint8_t difference = 0;

  for (size_t i = 0; i < length; i++) {

    difference |= first[i] ^ second[i];
  }

  return difference == 0;
}

void setAdminPassword(const String &password) {

  for (uint8_t i = 0; i < 16; i++) {

    config.passwordSalt[i] =
      os_random() & 0xFF;
  }

  calculatePasswordHash(
    password,
    config.passwordSalt,
    config.passwordHash
  );
}

// ==========================================================
// 7. EEPROM STORAGE
// ==========================================================

uint32_t calculateChecksum(
  const uint8_t *bytes,
  size_t length
) {

  uint32_t crc = 0xFFFFFFFFUL;

  for (size_t i = 0; i < length; i++) {

    crc ^= bytes[i];

    for (uint8_t bit = 0; bit < 8; bit++) {

      if (crc & 1) {

        crc = (crc >> 1) ^ 0xEDB88320UL;

      } else {

        crc >>= 1;
      }
    }
  }

  return ~crc;
}

uint32_t backupGeneration = 0;

bool readStateBackup(const char *path, StateBackup &record);
bool backupStateToSD();

bool readStateBackup(const char *path, StateBackup &record) {
  File f = SD.open(path, FILE_READ);
  if (!f) return false;
  bool ok = f.size() == sizeof(record) && f.read((uint8_t*)&record, sizeof(record)) == sizeof(record);
  f.close();
  return ok && record.crc == calculateChecksum((const uint8_t*)&record, offsetof(StateBackup, crc)) &&
    record.payload.config.magic == CONFIG_MAGIC && record.payload.config.version == CONFIG_VERSION &&
    record.payload.checksum == calculateChecksum((const uint8_t*)&record.payload, offsetof(PersistentData, checksum));
}

bool backupStateToSD() {
  if (!sdAvailable) return true;
  StateBackup record = {};
  record.generation = ++backupGeneration;
  record.payload = data;
  record.crc = calculateChecksum((const uint8_t*)&record, offsetof(StateBackup, crc));
  const char *path = (record.generation & 1) ? "/stateA.bin" : "/stateB.bin";
  if (SD.exists(path) && !SD.remove(path)) return false;
  File f = SD.open(path, FILE_WRITE);
  if (!f) return false;
  bool ok = f.write((const uint8_t*)&record, sizeof(record)) == sizeof(record);
  f.flush(); f.close();
  StateBackup check;
  return ok && readStateBackup(path, check) && check.generation == record.generation;
}

bool eepromWasInvalid = false;

bool savePersistentData() {

  data.checksum = calculateChecksum(
    (const uint8_t *)&data,
    offsetof(PersistentData, checksum)
  );

  EEPROM.put(0, data);

  bool success = EEPROM.commit();

  if (!success) {

    storageFault = true;

    Serial.println("EEPROM_SAVE_FAILED");
  }

  if (success && !backupStateToSD()) { storageFault = true; return false; }
  return success;
}

void setDefaultConfiguration() {

  memset(&data, 0, sizeof(data));

  config.magic = CONFIG_MAGIC;
  config.version = CONFIG_VERSION;

  copyString(
    config.adminUsername,
    sizeof(config.adminUsername),
    "admin"
  );

  String adminPassword = String(PRESET_ADMIN_PASSWORD);

  setAdminPassword(adminPassword);

  copyString(
    config.hotspotSSID,
    sizeof(config.hotspotSSID),
    PRESET_AP_SSID
  );

  copyString(
    config.hotspotPassword,
    sizeof(config.hotspotPassword),
    PRESET_AP_PASSWORD
  );

  config.tankShape = CYLINDRICAL;

  config.tankHeightCM = 100;
  config.tankRadiusCM = 40;

  config.tankLengthCM = 100;
  config.tankWidthCM = 100;

  config.sensorBottomDistanceCM = 110;

  config.fullThresholdPercent = 98;
  config.minimumWaterChangeL = 2;

  config.refillHours = DEFAULT_REFILL_HOURS;

  // No medicine dosing enabled by default.

  config.vazz.dosePerLitre = 0;
  config.acidac.dosePerLitre = 0;

  config.vazz.stockML = 0;
  config.acidac.stockML = 0;

  config.vazz.pumpFlowMLPerMinute = 0;
  config.acidac.pumpFlowMLPerMinute = 0;

  config.vazz.expectedDailyConsumptionML = 0;
  config.acidac.expectedDailyConsumptionML = 0;

  config.vazz.maximumDailyDoseML = 0;
  config.acidac.maximumDailyDoseML = 0;

  config.configurationComplete = false;
  config.automaticDosingEnabled = false;
  config.compatibilityConfirmed = false;

  runtime.scheduleMode = STANDARD_MODE;

  savePersistentData();

  // Credentials are intentionally not printed to Serial, webpages, or logs.
}

void enforcePresetCredentials() {
  uint8_t expected[32];
  calculatePasswordHash(String(PRESET_ADMIN_PASSWORD), config.passwordSalt, expected);
  bool changed = strcmp(config.adminUsername, PRESET_ADMIN_USER) != 0 ||
    strcmp(config.hotspotSSID, PRESET_AP_SSID) != 0 ||
    strcmp(config.hotspotPassword, PRESET_AP_PASSWORD) != 0 ||
    !constantTimeEqual(expected, config.passwordHash, 32);
  if (!changed) return;
  copyString(config.adminUsername, sizeof(config.adminUsername), PRESET_ADMIN_USER);
  copyString(config.hotspotSSID, sizeof(config.hotspotSSID), PRESET_AP_SSID);
  copyString(config.hotspotPassword, sizeof(config.hotspotPassword), PRESET_AP_PASSWORD);
  setAdminPassword(String(PRESET_ADMIN_PASSWORD));
  config.automaticDosingEnabled = false;
  savePersistentData();
}

void loadPersistentData() {

  EEPROM.begin(EEPROM_SIZE);

  EEPROM.get(0, data);

  uint32_t checksum = calculateChecksum(
    (const uint8_t *)&data,
    offsetof(PersistentData, checksum)
  );

  bool valid =
    config.magic == CONFIG_MAGIC &&
    config.version == CONFIG_VERSION &&
    checksum == data.checksum;

  if (!valid) {
    eepromWasInvalid = true;
    setDefaultConfiguration();

    return;
  }

  if (runtime.transactionPending) {

    runtime.reconciliationRequired = true;

    config.automaticDosingEnabled = false;

    savePersistentData();
  }

  Serial.println("EEPROM_CONFIGURATION_LOADED");
}

// ==========================================================
// 8. SD CARD AND LOG MANAGEMENT
// ==========================================================

String escapeCSV(String value) {

  value.replace("\"", "\"\"");
  value.replace("\r", " ");
  value.replace("\n", " ");

  return "\"" + value + "\"";
}

String getLogFilename() {

  String date = dateString();

  for (uint16_t index = 0; index < 1000; index++) {

    String path =
      "/logs/" +
      date +
      "_" +
      String(index) +
      ".csv";

    if (!SD.exists(path.c_str())) {
      return path;
    }

    File file = SD.open(path.c_str(), FILE_READ);

    if (!file) {
      continue;
    }

    uint32_t size = file.size();

    file.close();

    if (size < MAX_LOG_FILE_SIZE) {

      return path;
    }
  }

  return "";
}

bool writeLog(
  const String &event,
  const String &details
) {

  String line =
    escapeCSV(timestampString()) + "," +
    String(millis()) + "," +
    escapeCSV(event) + "," +
    escapeCSV(details);

  Serial.println(line);

  if (!sdAvailable) {

    storageFault = true;

    return false;
  }

  if (activeLogFile.length() == 0 ||
      activeLogFile.indexOf(dateString()) < 0) {

    activeLogFile = getLogFilename();
  }

  if (activeLogFile.length() == 0) {

    storageFault = true;

    return false;
  }

  File file = SD.open(
    activeLogFile.c_str(),
    FILE_WRITE
  );

  if (!file) {

    storageFault = true;

    return false;
  }

  if (file.size() >= MAX_LOG_FILE_SIZE) {

    file.close();

    activeLogFile = getLogFilename();

    if (activeLogFile.length() == 0) {

      storageFault = true;

      return false;
    }

    file = SD.open(
      activeLogFile.c_str(),
      FILE_WRITE
    );
  }

  if (!file) {

    storageFault = true;

    return false;
  }

  if (file.size() == 0) {

    file.println(
      "timestamp,uptime_ms,event,details"
    );
  }

  size_t written = file.println(line);

  file.flush();

  file.close();

  if (written < line.length()) {

    storageFault = true;

    return false;
  }

  return true;
}

void initializeSD() {

  SPI.begin();

  sdAvailable = SD.begin(SD_CS);

  if (!sdAvailable) {

    storageFault = true;

    Serial.println("SD_CARD_INITIALIZATION_FAILED");

    return;
  }

  if (!SD.exists("/logs")) {

    if (!SD.mkdir("/logs")) {

      storageFault = true;

      return;
    }
  }

  StateBackup a, b;
  bool va = readStateBackup("/stateA.bin", a);
  bool vb = readStateBackup("/stateB.bin", b);
  if (va || vb) {
    const StateBackup &latest = (va && (!vb || a.generation >= b.generation)) ? a : b;
    backupGeneration = latest.generation;
    if (eepromWasInvalid) {
      data = latest.payload;
      config.automaticDosingEnabled = false;
      runtime.reconciliationRequired = true;
      enforcePresetCredentials();
      savePersistentData();
    }
  }
  if (!backupStateToSD()) storageFault = true;

  writeLog(
    "SD_CARD_INITIALIZED",
    "MicroSD ready"
  );
}

// ==========================================================
// 9. PUMP SAFETY FUNCTIONS
// ==========================================================

void setPumpRelayStates(bool pump1On, bool pump2On) {
  // Never permit both active-HIGH relay outputs at the same time.
  if (pump1On && pump2On) {
    pump1On = false;
    pump2On = false;
  }

  digitalWrite(RELAY_PUMP1, pump1On ? RELAY_ON : RELAY_OFF);
  digitalWrite(RELAY_PUMP2, pump2On ? RELAY_ON : RELAY_OFF);
}

void stopBothPumps() {
  setPumpRelayStates(false, false);
  pumpState = PUMP_IDLE;
}

bool pumpsBusy() {

  return pumpState != PUMP_IDLE;
}

void updateErrorLED() {

  // Physical LED is reserved for confirmed ultrasonic failure.
  // Other faults remain available through the API and safety interlocks.
  digitalWrite(ERROR_LED, sensorAlarmLatched ? LED_ON : LED_OFF);
}

void abortDosing(const String &reason) {

  stopBothPumps();

  if (runtime.transactionPending) {

    runtime.reconciliationRequired = true;

    config.automaticDosingEnabled = false;

    savePersistentData();
  }

  writeLog(
    "DOSING_ABORTED",
    reason
  );

  updateErrorLED();
}

// ==========================================================
// 10. WATER TANK CALCULATIONS
// ==========================================================

float calculateWaterVolume(float heightCM) {

  if (!validNumber(heightCM)) {
    return 0;
  }

  heightCM = constrain(
    heightCM,
    0.0f,
    config.tankHeightCM
  );

  float volumeCM3 = 0;

  if (config.tankShape == CYLINDRICAL) {

    volumeCM3 =
      PI_VALUE *
      config.tankRadiusCM *
      config.tankRadiusCM *
      heightCM;

  } else {

    volumeCM3 =
      config.tankLengthCM *
      config.tankWidthCM *
      heightCM;
  }

  return volumeCM3 / 1000.0f;
}

void updateTankCapacity() {

  tankCapacityLitres = calculateWaterVolume(
    config.tankHeightCM
  );
}

bool tankIsFull() {

  return waterPercentage >=
         config.fullThresholdPercent;
}

// ==========================================================
// 11. ULTRASONIC SENSOR
// ==========================================================

float readDistanceCM() {

  digitalWrite(TRIG_PIN, LOW);

  delayMicroseconds(2);

  digitalWrite(TRIG_PIN, HIGH);

  delayMicroseconds(10);

  digitalWrite(TRIG_PIN, LOW);

  unsigned long duration = pulseIn(
    ECHO_PIN,
    HIGH,
    30000UL
  );

  if (duration == 0) {

    return NAN;
  }

  float distance =
    duration * 0.0343f / 2.0f;

  if (!validRange(distance, 2, 400)) {

    return NAN;
  }

  return distance;
}

float readFilteredDistance() {

  float values[5];

  uint8_t validCount = 0;

  for (uint8_t i = 0; i < 5; i++) {

    float value = readDistanceCM();

    if (validNumber(value)) {

      values[validCount++] = value;
    }

    delay(60);

    yield();
  }

  if (validCount < 3) {

    return NAN;
  }

  for (uint8_t i = 0; i < validCount; i++) {

    for (uint8_t j = i + 1; j < validCount; j++) {

      if (values[j] < values[i]) {

        float temporary = values[i];

        values[i] = values[j];

        values[j] = temporary;
      }
    }
  }

  return values[validCount / 2];
}

bool updateWaterMeasurement() {
  static bool sampled = false;
  if (sampled && !elapsedMS(lastSensorReadMS, SENSOR_INTERVAL_MS)) return !sensorError;
  sampled = true;
  lastSensorReadMS = millis();
  

  float distance = readFilteredDistance();
Serial.print("Distance: ");
Serial.print(distance);
Serial.println(" cm");

Serial.print("Tank Height: ");
Serial.println(config.tankHeightCM);

Serial.print("Sensor Bottom Distance: ");
Serial.println(config.sensorBottomDistanceCM);

  bool valid =
    validNumber(distance) &&
    distance <=
      config.sensorBottomDistanceCM + 3 &&
    distance >=
      config.sensorBottomDistanceCM -
      config.tankHeightCM - 3;

  if (!valid) {

    sensorRecoveryCount = 0;

    if (sensorFailureCount < 255) {

      sensorFailureCount++;
    }

    // Immediately stop an active dosing operation
    // when a measurement becomes invalid.

    if (pumpsBusy()) {

      sensorError = true;

      abortDosing(
        "Invalid ultrasonic measurement"
      );
    }

    if (
      sensorFailureCount >=
      SENSOR_FAILURE_LIMIT
    ) {

      if (!sensorAlarmLatched) {

        writeLog(
          "ULTRASONIC_SENSOR_ERROR",
          "No reliable water measurement"
        );
      }

      sensorError = true;
      sensorAlarmLatched = true;
    }

    // Block dosing immediately, even before the visible alarm threshold.
    sensorError = true;
    updateErrorLED();

    return false;
  }

  sensorFailureCount = 0;
  sensorAlarmLatched = false;
  updateErrorLED();

  waterHeightCM =
    config.sensorBottomDistanceCM - distance;

  waterHeightCM = constrain(
    waterHeightCM,
    0.0f,
    config.tankHeightCM
  );

  updateTankCapacity();

  waterLitres =
    calculateWaterVolume(waterHeightCM);

  waterPercentage =
    tankCapacityLitres > 0
    ? waterLitres / tankCapacityLitres * 100
    : 0;

  if (sensorError) {

    sensorRecoveryCount++;

    if (
      sensorRecoveryCount >=
      SENSOR_RECOVERY_LIMIT
    ) {

      sensorError = false;
      sensorAlarmLatched = false;

      sensorRecoveryCount = 0;

      writeLog(
        "ULTRASONIC_SENSOR_RECOVERED",
        "Reliable measurements restored"
      );
    }
  }

  updateErrorLED();

  return !sensorError;
}

void handleSensorMonitoring() {

  if (!elapsedMS(
    lastSensorReadMS,
    SENSOR_INTERVAL_MS
  )) {

    return;
  }

  updateWaterMeasurement();
  
}

// ==========================================================
// 12. CONFIGURATION VALIDATION
// ==========================================================

bool validateMedicine(
  const MedicineConfig &medicine
) {

  return
    validRange(
      medicine.dosePerLitre,
      0.000001f,
      1000
    ) &&
    validRange(
      medicine.stockML,
      0,
      10000000
    ) &&
    validRange(
      medicine.pumpFlowMLPerMinute,
      0.01f,
      100000
    ) &&
    validRange(
      medicine.expectedDailyConsumptionML,
      0.01f,
      10000000
    ) &&
    validRange(
      medicine.maximumDailyDoseML,
      0.01f,
      10000000
    );
}

bool validateConfiguration() {

  if (
    config.tankShape != CYLINDRICAL &&
    config.tankShape != RECTANGULAR
  ) {

    return false;
  }

  if (!validRange(
    config.tankHeightCM,
    5,
    380
  )) {

    return false;
  }

  if (!validRange(
    config.sensorBottomDistanceCM,
    config.tankHeightCM + 2,
    400
  )) {

    return false;
  }

  if (config.tankShape == CYLINDRICAL) {

    if (!validRange(
      config.tankRadiusCM,
      1,
      1000
    )) {

      return false;
    }

  } else {

    if (
      !validRange(
        config.tankLengthCM,
        1,
        2000
      ) ||
      !validRange(
        config.tankWidthCM,
        1,
        2000
      )
    ) {

      return false;
    }
  }

  if (
    config.refillHours < 1 ||
    config.refillHours > 168
  ) {

    return false;
  }

  if (
    !validRange(
      config.fullThresholdPercent,
      90,
      100
    ) ||
    !validRange(
      config.minimumWaterChangeL,
      0.01f,
      1000
    )
  ) {

    return false;
  }

  if (
    !validateMedicine(config.vazz) ||
    !validateMedicine(config.acidac)
  ) {

    return false;
  }

  return true;
}

// ==========================================================
// 13. CLOCK AND DAILY COUNTERS
// ==========================================================

void handleClock() {

  uint32_t now = currentEpoch();

  if (now == 0) {

    if (clockValid && pumpsBusy()) {

      abortDosing("Clock unavailable");
    }

    clockValid = false;

    return;
  }

  if (clockValid && lastClockEpoch != 0) {

    uint32_t expected =
      lastClockEpoch +
      (millis() - lastClockMillis) / 1000;

    int64_t difference =
      (int64_t)now - expected;

    if (
      difference < -120 ||
      difference > 120
    ) {

      config.automaticDosingEnabled = false;

      runtime.reconciliationRequired = true;

      if (pumpsBusy()) {

        abortDosing("Unexpected clock change");

      } else {

        savePersistentData();
      }

      writeLog(
        "CLOCK_CHANGE_DETECTED",
        "Administrator review required"
      );
    }
  }

  if (!clockValid) {

    writeLog(
      "CLOCK_SYNCHRONIZED",
      String(now)
    );
  }

  clockValid = true;

  lastClockEpoch = now;
  lastClockMillis = millis();

  uint32_t day = localDayNumber(now);

  if (runtime.currentDay != day) {

    if (pumpsBusy()) {
      return;
    }

    if (
      runtime.currentDay != 0 &&
      day < runtime.currentDay
    ) {

      config.automaticDosingEnabled = false;

      runtime.reconciliationRequired = true;

      savePersistentData();

      return;
    }

    runtime.currentDay = day;

    runtime.triggersToday = 0;
    runtime.dosesToday = 0;

    config.vazz.dispensedTodayML = 0;
    config.acidac.dispensedTodayML = 0;

    savePersistentData();

    writeLog(
      "DAILY_COUNTERS_RESET",
      String(day)
    );
  }
}

// ==========================================================
// 14. MEDICINE STOCK MANAGEMENT
// ==========================================================

float calculateRemainingDays(
  const MedicineConfig &medicine
) {

  if (
    medicine.expectedDailyConsumptionML <= 0
  ) {

    return -1;
  }

  return
    medicine.stockML /
    medicine.expectedDailyConsumptionML;
}

bool medicineLowStock(
  const MedicineConfig &medicine
) {

  float days = calculateRemainingDays(medicine);

  return days >= 0 &&
         days <= LOW_STOCK_DAYS;
}

bool checkMedicineStock(
  float vazzML,
  float acidacML
) {

  return
    config.vazz.stockML >= vazzML &&
    config.acidac.stockML >= acidacML;
}

bool checkDailyDoseLimits(
  float vazzML,
  float acidacML
) {

  return
    config.vazz.dispensedTodayML + vazzML <=
      config.vazz.maximumDailyDoseML &&
    config.acidac.dispensedTodayML + acidacML <=
      config.acidac.maximumDailyDoseML;
}

// ==========================================================
// 15. TRIGGER SCHEDULING
// ==========================================================

uint32_t refillIntervalSeconds() {

  return (uint32_t)config.refillHours * 3600UL;
}

void advanceStandardSchedule(uint32_t now) {

  uint32_t interval = refillIntervalSeconds();

  if (runtime.nextStandardTrigger == 0) {

    runtime.nextStandardTrigger =
      now + interval;
  }

  while (runtime.nextStandardTrigger <= now) {

    runtime.nextStandardTrigger += interval;
  }
}

void scheduleNextCheck(uint32_t now) {

  advanceStandardSchedule(now);

  if (tankIsFull()) {

    runtime.scheduleMode = STANDARD_MODE;

    runtime.nextTriggerTime =
      runtime.nextStandardTrigger;

    writeLog(
      "STANDARD_TRIGGER_SCHEDULED",
      "Next epoch=" +
      String(runtime.nextTriggerTime)
    );

  } else {

    runtime.scheduleMode = CONDITIONAL_MODE;

    uint32_t nextRecheck =
      now + RECHECK_SECONDS;

    runtime.nextTriggerTime =
      min(
        nextRecheck,
        runtime.nextStandardTrigger
      );

    writeLog(
      "CONDITIONAL_TRIGGER_SCHEDULED",
      "Next epoch=" +
      String(runtime.nextTriggerTime)
    );
  }
}

// ==========================================================
// 16. SEQUENTIAL MEDICINE DISPENSING
// ==========================================================

bool startDosingTransaction(
  float eligibleWaterLitres
) {

  if (
    pumpsBusy() ||
    sensorError ||
    storageFault ||
    !clockValid ||
    runtime.reconciliationRequired ||
    !config.automaticDosingEnabled ||
    !config.compatibilityConfirmed
  ) {

    return false;
  }

  if (
    !validNumber(eligibleWaterLitres) ||
    eligibleWaterLitres <= 0
  ) {

    return false;
  }

  plannedVazzML =
    eligibleWaterLitres *
    config.vazz.dosePerLitre;

  plannedAcidacML =
    eligibleWaterLitres *
    config.acidac.dosePerLitre;

  if (
    !validNumber(plannedVazzML) ||
    !validNumber(plannedAcidacML)
  ) {

    return false;
  }

  if (!checkMedicineStock(
    plannedVazzML,
    plannedAcidacML
  )) {

    medicineShortage = true;

    stopBothPumps();

    writeLog(
      "MEDICINE_SHORTAGE",
      "Required VAZZ=" +
      String(plannedVazzML, 3) +
      "; Required ACIDAC=" +
      String(plannedAcidacML, 3)
    );

    updateErrorLED();

    return false;
  }

  medicineShortage = false;

  if (!checkDailyDoseLimits(
    plannedVazzML,
    plannedAcidacML
  )) {

    runtimeLimitFault = true;

    writeLog(
      "DAILY_DOSE_LIMIT_REACHED",
      "Both pumps blocked"
    );

    updateErrorLED();

    return false;
  }

  double duration1 =
    plannedVazzML /
    config.vazz.pumpFlowMLPerMinute *
    60000.0;

  double duration2 =
    plannedAcidacML /
    config.acidac.pumpFlowMLPerMinute *
    60000.0;

  if (
    !isfinite(duration1) ||
    !isfinite(duration2) ||
    duration1 < 100 ||
    duration2 < 100 ||
    duration1 > MAX_PUMP_RUNTIME_MS ||
    duration2 > MAX_PUMP_RUNTIME_MS
  ) {

    runtimeLimitFault = true;

    writeLog(
      "PUMP_RUNTIME_LIMIT_ERROR",
      "Calculated runtime outside limits"
    );

    updateErrorLED();

    return false;
  }

  pump1RuntimeMS = (uint32_t)duration1;
  pump2RuntimeMS = (uint32_t)duration2;

  runtime.transactionID++;

  runtime.transactionPending = true;

  runtime.pendingVazzML = plannedVazzML;
  runtime.pendingAcidacML = plannedAcidacML;

  runtime.pendingWaterLitres = waterLitres;

  // Persist transaction before activating either pump.

  if (!savePersistentData()) {

    abortDosing(
      "Cannot save dosing transaction"
    );

    return false;
  }

  if (!writeLog(
    "DOSING_TRANSACTION_STARTED",
    "ID=" + String(runtime.transactionID) +
    "; Eligible water L=" +
    String(eligibleWaterLitres, 3) +
    "; VAZZ ml=" +
    String(plannedVazzML, 3) +
    "; ACIDAC ml=" +
    String(plannedAcidacML, 3)
  )) {

    abortDosing(
      "Cannot record dosing transaction"
    );

    return false;
  }

  if (!writeLog(
    "VAZZ_PUMP_START",
    "Runtime ms=" +
    String(pump1RuntimeMS)
  )) {

    abortDosing(
      "Cannot record pump start"
    );

    return false;
  }

  pumpState = PUMP1_RUNNING;

  pumpStartedMS = millis();

  pumpDeadlineMS =
    pumpStartedMS + pump1RuntimeMS;

  setPumpRelayStates(true, false);

  return true;
}

void finishDosingTransaction() {

  stopBothPumps();

  uint32_t now = currentEpoch();

  runtime.lastDispensedTime = now;

  runtime.dosesToday++;

  runtime.previousWaterLitres =
    runtime.pendingWaterLitres;

  runtime.baselineEstablished = true;

  runtime.transactionPending = false;

  runtime.pendingVazzML = 0;
  runtime.pendingAcidacML = 0;

  runtime.pendingWaterLitres = 0;

  scheduleNextCheck(now);

  if (!savePersistentData()) {

    runtime.reconciliationRequired = true;

    config.automaticDosingEnabled = false;

    return;
  }

  writeLog(
    "DOSING_TRANSACTION_COMPLETED",
    "ID=" + String(runtime.transactionID) +
    "; VAZZ ml=" +
    String(plannedVazzML, 3) +
    "; ACIDAC ml=" +
    String(plannedAcidacML, 3)
  );

  if (medicineLowStock(config.vazz)) {

    writeLog(
      "VAZZ_LOW_STOCK",
      "Estimated days=" +
      String(
        calculateRemainingDays(config.vazz),
        2
      )
    );
  }

  if (medicineLowStock(config.acidac)) {

    writeLog(
      "ACIDAC_LOW_STOCK",
      "Estimated days=" +
      String(
        calculateRemainingDays(config.acidac),
        2
      )
    );
  }

  updateErrorLED();
}

void handlePumpOperation() {

  if (pumpState == PUMP_IDLE) {
    return;
  }

  if (
    sensorError ||
    storageFault ||
    !clockValid ||
    !config.automaticDosingEnabled
  ) {

    abortDosing("Safety interlock activated");

    return;
  }

  if (!deadlineReached(pumpDeadlineMS)) {

    return;
  }

  uint32_t now = currentEpoch();

  switch (pumpState) {

    case PUMP1_RUNNING: {

      setPumpRelayStates(false, false);

      config.vazz.stockML = max(
        0.0f,
        config.vazz.stockML - plannedVazzML
      );

      config.vazz.dispensedTodayML +=
        plannedVazzML;

      config.vazz.lastDispensedTime = now;

      runtime.pendingVazzML = 0;

      if (!savePersistentData()) {

        abortDosing("VAZZ stock save failed");

        return;
      }

      if (!writeLog(
        "VAZZ_PUMP_COMPLETED",
        "Estimated dispensed ml=" +
        String(plannedVazzML, 3) +
        "; Remaining ml=" +
        String(config.vazz.stockML, 3)
      )) {

        abortDosing("VAZZ completion log failed");

        return;
      }

      pumpState = PUMP_WAITING;

      pumpDeadlineMS =
        millis() + PUMP_GAP_MS;

      break;
    }

    case PUMP_WAITING: {

      if (
        config.acidac.stockML <
        plannedAcidacML
      ) {

        medicineShortage = true;

        abortDosing("ACIDAC stock insufficient");

        return;
      }

      if (!writeLog(
        "ACIDAC_PUMP_START",
        "Runtime ms=" +
        String(pump2RuntimeMS)
      )) {

        abortDosing("ACIDAC start log failed");

        return;
      }

      pumpState = PUMP2_RUNNING;

      pumpStartedMS = millis();

      pumpDeadlineMS =
        pumpStartedMS + pump2RuntimeMS;

      setPumpRelayStates(false, true);

      break;
    }

    case PUMP2_RUNNING: {

      setPumpRelayStates(false, false);

      config.acidac.stockML = max(
        0.0f,
        config.acidac.stockML -
        plannedAcidacML
      );

      config.acidac.dispensedTodayML +=
        plannedAcidacML;

      config.acidac.lastDispensedTime = now;

      runtime.pendingAcidacML = 0;

      if (!savePersistentData()) {

        abortDosing("ACIDAC stock save failed");

        return;
      }

      if (!writeLog(
        "ACIDAC_PUMP_COMPLETED",
        "Estimated dispensed ml=" +
        String(plannedAcidacML, 3) +
        "; Remaining ml=" +
        String(config.acidac.stockML, 3)
      )) {

        abortDosing(
          "ACIDAC completion log failed"
        );

        return;
      }

      finishDosingTransaction();

      break;
    }

    default: {

      abortDosing("Invalid pump state");

      break;
    }
  }
}

// ==========================================================
// 17. AUTOMATIC DOSING DECISION ENGINE
// ==========================================================

void executeScheduledTrigger() {

  uint32_t now = currentEpoch();

  if (
    now == 0 ||
    pumpsBusy() ||
    !config.automaticDosingEnabled ||
    runtime.reconciliationRequired ||
    storageFault
  ) {

    return;
  }

  runtime.triggersToday++;

  writeLog(
    "TRIGGER_EXECUTED",
    "Mode=" +
    String(runtime.scheduleMode)
  );

  if (!updateWaterMeasurement()) {

    runtime.nextTriggerTime =
      now + RECHECK_SECONDS;

    savePersistentData();

    writeLog(
      "TRIGGER_SKIPPED",
      "Sensor measurement unavailable"
    );

    return;
  }

  writeLog(
    "WATER_MEASURED",
    "Water L=" +
    String(waterLitres, 3) +
    "; Level percent=" +
    String(waterPercentage, 2)
  );

  bool standardTrigger =
    now >= runtime.nextStandardTrigger;

  if (standardTrigger) {

    runtime.originalTriggerTime =
      runtime.nextStandardTrigger;

    advanceStandardSchedule(now);

    writeLog(
      "STANDARD_TRIGGER",
      "Original scheduled epoch=" +
      String(runtime.originalTriggerTime)
    );
  }

  float eligibleWaterLitres = 0;

  if (!runtime.baselineEstablished) {

    // Initial dosing is permitted only after the
    // administrator confirms untreated water.

    eligibleWaterLitres = waterLitres;

    writeLog(
      "INITIAL_WATER_DOSE",
      "Eligible water L=" +
      String(eligibleWaterLitres, 3)
    );

  } else {

    float difference =
      waterLitres -
      runtime.previousWaterLitres;

    if (
      difference >=
      config.minimumWaterChangeL
    ) {

      eligibleWaterLitres = difference;

      writeLog(
        "WATER_INCREASE_DETECTED",
        "Previous L=" +
        String(runtime.previousWaterLitres, 3) +
        "; Current L=" +
        String(waterLitres, 3) +
        "; Increase L=" +
        String(difference, 3)
      );

    } else if (
      difference <=
      -config.minimumWaterChangeL
    ) {

      runtime.previousWaterLitres =
        waterLitres;

      writeLog(
        "WATER_DECREASE_DETECTED",
        "No additional medicine"
      );

    } else {

      writeLog(
        "WATER_LEVEL_UNCHANGED",
        "No additional medicine"
      );
    }
  }

  if (
    eligibleWaterLitres <
    config.minimumWaterChangeL
  ) {

    scheduleNextCheck(now);

    savePersistentData();

    return;
  }

  if (!startDosingTransaction(
    eligibleWaterLitres
  )) {

    if (!runtime.reconciliationRequired) {

      runtime.nextTriggerTime =
        now + RECHECK_SECONDS;

      savePersistentData();
    }

    writeLog(
      "DOSING_NOT_STARTED",
      "Safety or configuration condition"
    );
  }
}

void handleAutomaticDosing() {

  if (
    !config.automaticDosingEnabled ||
    !config.configurationComplete ||
    !config.compatibilityConfirmed ||
    !clockValid ||
    pumpsBusy() ||
    storageFault ||
    runtime.reconciliationRequired
  ) {

    return;
  }

  if (!validateConfiguration()) {

    configurationFault = true;

    config.automaticDosingEnabled = false;

    savePersistentData();

    writeLog(
      "INVALID_CONFIGURATION",
      "Automatic dosing disabled"
    );

    return;
  }

  uint32_t now = currentEpoch();

  if (
    runtime.nextTriggerTime == 0 ||
    runtime.nextStandardTrigger == 0
  ) {

    config.automaticDosingEnabled = false;

    runtime.reconciliationRequired = true;

    savePersistentData();

    return;
  }

  if (now >= runtime.nextTriggerTime) {

    executeScheduledTrigger();
  }
}

// ==========================================================
// 18. WIFI AND HOTSPOT MANAGEMENT
// ==========================================================

void startHotspot() {

  if (hotspotActive) {
    return;
  }

  WiFi.mode(WIFI_AP_STA);

  IPAddress ip(192, 168, 4, 1);
  IPAddress gateway(192, 168, 4, 1);
  IPAddress subnet(255, 255, 255, 0);

  WiFi.softAPConfig(
    ip,
    gateway,
    subnet
  );

bool success = WiFi.softAP(
  config.hotspotSSID,
  config.hotspotPassword
);

Serial.print("Hotspot SSID: ");
Serial.println(config.hotspotSSID);

// Existing hotspot password is retained; never print it on routine boot.

Serial.print("Hotspot IP Address: ");
Serial.println(WiFi.softAPIP());

  hotspotActive = success;

  if (success) {

    writeLog(
      "HOTSPOT_STARTED",
      "SSID=" +
      String(config.hotspotSSID) +
      "; IP=" +
      WiFi.softAPIP().toString()
    );

  } else {

    writeLog(
      "HOTSPOT_START_FAILED",
      "Unable to initialize hotspot"
    );
  }
}

void stopHotspot() {

  if (!hotspotActive) {
    return;
  }

  WiFi.softAPdisconnect(true);

  WiFi.mode(WIFI_STA);

  hotspotActive = false;

  writeLog(
    "HOTSPOT_STOPPED",
    "Router connection available"
  );
}

void startMDNS() {

  if (mdnsStarted) {

    MDNS.close();

    mdnsStarted = false;
  }

  if (MDNS.begin("agridose")) {

    MDNS.addService(
      "http",
      "tcp",
      80
    );

    MDNS.addService(
      "agridose",
      "tcp",
      80
    );

    mdnsStarted = true;

    writeLog(
      "MDNS_STARTED",
      "agridose.local"
    );
  }
}

void beginRouterConnection() {

  if (strlen(config.wifiSSID) == 0) {

    startHotspot();

    return;
  }

  WiFi.mode(
    hotspotActive
    ? WIFI_AP_STA
    : WIFI_STA
  );

  WiFi.begin(
    config.wifiSSID,
    config.wifiPassword
  );

  routerConnecting = true;

  wifiConnectionStartedMS = millis();

  lastWiFiRetryMS = millis();

  writeLog(
    "WIFI_CONNECTION_ATTEMPT",
    "SSID=" +
    String(config.wifiSSID)
  );
}

void initializeWiFi() {

  WiFi.persistent(false);

  WiFi.setAutoReconnect(true);

  WiFi.hostname(
    ("agridose-" + deviceID()).c_str()
  );

  if (strlen(config.wifiSSID) == 0) {

    startHotspot();

    startMDNS();

  } else {

    beginRouterConnection();
  }
}

void handleWiFi() {

  if (WiFi.status() == WL_CONNECTED) {

    String currentIP =
      WiFi.localIP().toString();

    if (!routerConnected) {

      routerConnected = true;
      routerConnecting = false;

      writeLog(
        "WIFI_CONNECTED",
        "SSID=" +
        WiFi.SSID() +
        "; IP=" +
        currentIP
      );

      if (
        previousIPAddress.length() > 0 &&
        previousIPAddress != currentIP
      ) {

        writeLog(
          "IP_ADDRESS_CHANGED",
          "Old=" +
          previousIPAddress +
          "; New=" +
          currentIP
        );
      }

      previousIPAddress = currentIP;

      stopHotspot();

      startMDNS();

      // NTP works only when a time server is reachable.
      configTime(
        0,
        0,
        "pool.ntp.org",
        "time.google.com"
      );
    }

    if (currentIP != previousIPAddress) {

      writeLog(
        "IP_ADDRESS_CHANGED",
        "Old=" +
        previousIPAddress +
        "; New=" +
        currentIP
      );

      previousIPAddress = currentIP;
    }

    return;
  }

  if (routerConnected) {

    routerConnected = false;

    writeLog(
      "WIFI_DISCONNECTED",
      "Router connection lost"
    );

    startHotspot();

    startMDNS();
  }

  if (
    routerConnecting &&
    elapsedMS(
      wifiConnectionStartedMS,
      WIFI_TIMEOUT_MS
    )
  ) {

    routerConnecting = false;

    startHotspot();

    startMDNS();

    writeLog(
      "WIFI_CONNECTION_TIMEOUT",
      "Hotspot fallback active"
    );
  }

  if (
    !routerConnecting &&
    strlen(config.wifiSSID) > 0 &&
    elapsedMS(
      lastWiFiRetryMS,
      WIFI_RETRY_MS
    )
  ) {

    beginRouterConnection();
  }
}

// ==========================================================
// 19. HTTP RESPONSE UTILITIES
// ==========================================================

void sendJSON(
  int status,
  JsonDocument &document
) {

  String response;

  serializeJson(document, response);

  server.sendHeader(
    "Cache-Control",
    "no-store"
  );

  server.send(
    status,
    "application/json",
    response
  );
}

void sendResult(
  int status,
  bool success,
  const String &message
) {

  StaticJsonDocument<384> response;

  response["success"] = success;
  response["message"] = message;

  sendJSON(status, response);
}

bool readJSON(JsonDocument &document) {

  if (!server.hasArg("plain")) {

    sendResult(
      400,
      false,
      "JSON body required"
    );

    return false;
  }

  if (server.arg("plain").length() > 4096) {

    sendResult(
      413,
      false,
      "Request body too large"
    );

    return false;
  }

  DeserializationError error =
    deserializeJson(
      document,
      server.arg("plain")
    );

  if (error || !document.is<JsonObject>()) {

    sendResult(
      400,
      false,
      "Invalid JSON body"
    );

    return false;
  }

  return true;
}

// ==========================================================
// 20. ADMIN AUTHENTICATION
// ==========================================================

bool authenticateAdmin() {

  if (
    loginFailureCount >= 5 &&
    !elapsedMS(
      lastLoginFailureMS,
      60000UL
    )
  ) {

    sendResult(
      429,
      false,
      "Too many attempts. Retry later."
    );

    return false;
  }

  if (loginFailureCount >= 5) {

    loginFailureCount = 0;
  }

  String authorization =
    server.header("Authorization");

  if (!authorization.startsWith("Basic ")) {

    server.sendHeader(
      "WWW-Authenticate",
      "Basic realm=\"AgriDose\""
    );

    sendResult(
      401,
      false,
      "Administrator authentication required"
    );

    return false;
  }

  String encoded =
    authorization.substring(6);

  if (encoded.length() > 256) {

    sendResult(
      401,
      false,
      "Invalid credentials"
    );

    return false;
  }

  const char alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
    "abcdefghijklmnopqrstuvwxyz"
    "0123456789+/";

  String decoded;

  uint32_t value = 0;

  int bits = -8;

  for (
    unsigned int i = 0;
    i < encoded.length();
    i++
  ) {

    char character = encoded[i];

    if (character == '=') {
      break;
    }

    const char *position =
      strchr(alphabet, character);

    if (!position) {

      sendResult(
        401,
        false,
        "Invalid authorization"
      );

      return false;
    }

    value =
      (value << 6) |
      (position - alphabet);

    bits += 6;

    if (bits >= 0) {

      decoded +=
        (char)((value >> bits) & 0xFF);

      bits -= 8;
    }
  }

  int separator = decoded.indexOf(':');

  if (separator < 0) {

    sendResult(
      401,
      false,
      "Invalid credentials"
    );

    return false;
  }

  String username =
    decoded.substring(0, separator);

  String password =
    decoded.substring(separator + 1);

  uint8_t candidateHash[32];

  calculatePasswordHash(
    password,
    config.passwordSalt,
    candidateHash
  );

  bool valid =
    username == config.adminUsername &&
    constantTimeEqual(
      candidateHash,
      config.passwordHash,
      32
    );

  if (!valid) {

    loginFailureCount++;

    lastLoginFailureMS = millis();

    writeLog(
      "LOGIN_FAILED",
      "Client IP=" +
      server.client().remoteIP().toString()
    );

    sendResult(
      401,
      false,
      "Invalid username or password"
    );

    return false;
  }

  loginFailureCount = 0;

  return true;
}

bool requireIdleController() {

  if (pumpsBusy()) {

    sendResult(
      409,
      false,
      "Dosing in progress. Retry after completion."
    );

    return false;
  }

  return true;
}

// ==========================================================
// 21. PUBLIC IP IDENTIFICATION WEBSITE
// ==========================================================

void handleIdentificationWebsite() {

  String ip =
    routerConnected
    ? WiFi.localIP().toString()
    : WiFi.softAPIP().toString();

  String mode =
    routerConnected
    ? "Router Wi-Fi"
    : "Local ESP8266 Hotspot";

  String html;

  html.reserve(3000);

  html =
    "<!DOCTYPE html>"
    "<html lang='en'>"
    "<head>"
    "<meta charset='UTF-8'>"
    "<meta name='viewport' "
    "content='width=device-width,initial-scale=1'>"
    "<title>AgriDose Controller</title>"
    "<style>"
    "*{box-sizing:border-box}"
    "body{margin:0;min-height:100vh;"
    "display:grid;place-items:center;"
    "background:#eef5f2;font-family:Arial,sans-serif;"
    "color:#183c35;padding:20px}"
    ".card{width:100%;max-width:420px;"
    "background:white;border-radius:24px;"
    "padding:35px;text-align:center;"
    "box-shadow:0 15px 50px #163d3520}"
    ".logo{font-size:48px}"
    "h1{margin:12px 0;font-size:28px}"
    ".online{color:#16836b;font-weight:bold}"
    ".ip{background:#edf7f3;padding:20px;"
    "border-radius:14px;font-size:28px;"
    "font-weight:bold;margin:20px 0;"
    "user-select:all}"
    ".muted{color:#667872;font-size:14px;"
    "line-height:1.7}"
    "button{border:0;border-radius:12px;"
    "background:#16836b;color:white;"
    "padding:14px 25px;font-size:16px;"
    "cursor:pointer;width:100%}"
    "</style>"
    "</head>"
    "<body>"
    "<main class='card'>"
    "<div class='logo'>&#128167;</div>"
    "<h1>AgriDose</h1>"
    "<p class='online'>&#9679; Device Online</p>"
    "<p class='muted'>";

  html += mode;

  html +=
    "</p>"
    "<p>Current IP Address</p>"
    "<div class='ip' id='ip'>";

  html += ip;

  html +=
    "</div>"
    "<button onclick='copyIP()'>"
    "Copy IP Address"
    "</button>"
    "<p class='muted'>"
    "Open the AgriDose Android application "
    "and enter this IP address to connect."
    "</p>"
    "<p class='muted'>"
    "Device identification only."
    "</p>"
    "</main>"
    "<script>"
    "function copyIP(){"
    "const e=document.getElementById('ip');"
    "const r=document.createRange();"
    "r.selectNodeContents(e);"
    "const s=window.getSelection();"
    "s.removeAllRanges();s.addRange(r);"
    "try{document.execCommand('copy');}"
    "catch(e){}"
    "}"
    "</script>"
    "</body></html>";

  server.sendHeader(
    "Cache-Control",
    "no-store"
  );

  server.send(
    200,
    "text/html",
    html
  );

  writeLog(
    "WEBSITE_ACCESSED",
    "Client IP=" +
    server.client().remoteIP().toString()
  );
}

// ==========================================================
// 22. LOGIN API
// ==========================================================

void handleLogin() {

  if (!authenticateAdmin()) {
    return;
  }

  writeLog(
    "LOGIN_SUCCESS",
    "Client IP=" +
    server.client().remoteIP().toString()
  );

  StaticJsonDocument<512> response;

  response["success"] = true;

  response["device_id"] = deviceID();

  response["device_name"] =
    "AgriDose Controller";

  response["username"] =
    config.adminUsername;

  response["firmware_version"] = "1.0.0";

  sendJSON(200, response);
}

// ==========================================================
// 23. STATUS API
// ==========================================================

void addMedicineStatus(
  JsonObject object,
  const MedicineConfig &medicine
) {

  object["dose_ml_per_litre"] =
    medicine.dosePerLitre;

  object["remaining_stock_ml"] =
    medicine.stockML;

  object["pump_flow_ml_min"] =
    medicine.pumpFlowMLPerMinute;

  object["expected_daily_consumption_ml"] =
    medicine.expectedDailyConsumptionML;

  object["maximum_daily_dose_ml"] =
    medicine.maximumDailyDoseML;

  object["dispensed_today_ml"] =
    medicine.dispensedTodayML;

  object["last_dispensed_epoch"] =
    medicine.lastDispensedTime;

  float days =
    calculateRemainingDays(medicine);

  if (days < 0) {

    object["estimated_days_remaining"] =
      nullptr;

  } else {

    object["estimated_days_remaining"] =
      days;
  }

  object["low_stock"] =
    medicineLowStock(medicine);

  object["stock_is_estimated"] = true;
}

void handleStatus() {

  if (!authenticateAdmin()) {
    return;
  }

  StaticJsonDocument<3072> response;

  uint32_t now = currentEpoch();

  response["success"] = true;
  response["device_id"] = deviceID();

  response["online"] = true;

  response["connection_mode"] =
    routerConnected
    ? "wifi"
    : "hotspot";

  response["ip_address"] =
    routerConnected
    ? WiFi.localIP().toString()
    : WiFi.softAPIP().toString();

  response["clock_valid"] = clockValid;
  response["current_epoch"] = now;

  response["configured"] =
    config.configurationComplete;

  response["automatic_dosing_enabled"] =
    config.automaticDosingEnabled;

  response["water_measurement_valid"] =
    !sensorError &&
    sensorFailureCount == 0;

  response["water_litres"] =
    waterLitres;

  response["tank_capacity_litres"] =
    tankCapacityLitres;

  response["water_height_cm"] =
    waterHeightCM;

  response["water_percentage"] =
    waterPercentage;

  response["tank_full"] =
    tankIsFull();

  response["last_dispensed_epoch"] =
    runtime.lastDispensedTime;

  response["triggers_today"] =
    runtime.triggersToday;

  response["doses_today"] =
    runtime.dosesToday;

  response["refill_hours"] =
    config.refillHours;

  response["schedule_mode"] =
    runtime.scheduleMode == STANDARD_MODE
    ? "standard"
    : "conditional";

  response["original_trigger_epoch"] =
    runtime.originalTriggerTime;

  response["next_trigger_epoch"] =
    runtime.nextTriggerTime;

  response["next_standard_trigger_epoch"] =
    runtime.nextStandardTrigger;

  response["next_trigger_seconds"] =
    clockValid &&
    runtime.nextTriggerTime > now
    ? runtime.nextTriggerTime - now
    : 0;

  response["pump1_running"] =
    pumpState == PUMP1_RUNNING;

  response["pump2_running"] =
    pumpState == PUMP2_RUNNING;

  response["dosing_in_progress"] =
    pumpsBusy();

  response["sensor_error"] =
    sensorError;

  response["medicine_shortage"] =
    medicineShortage;

  response["storage_error"] =
    storageFault;

  response["configuration_error"] =
    configurationFault;

  response["runtime_limit_error"] =
    runtimeLimitFault;

  response["sd_card_available"] =
    sdAvailable;

  response["reconciliation_required"] =
    runtime.reconciliationRequired;

  response["transaction_pending"] =
    runtime.transactionPending;

  response["pending_vazz_ml"] =
    runtime.pendingVazzML;

  response["pending_acidac_ml"] =
    runtime.pendingAcidacML;

  response["sensor_consecutive_failures"] = sensorFailureCount;
  response["sensor_consecutive_valid_measurements"] = sensorRecoveryCount;
  response["sensor_alarm_confirmed"] = sensorAlarmLatched;
  response["error_led_on"] =
    digitalRead(ERROR_LED) == LED_ON;

  JsonObject vazz =
    response.createNestedObject("vazz");

  JsonObject acidac =
    response.createNestedObject("acidac");

  addMedicineStatus(
    vazz,
    config.vazz
  );

  addMedicineStatus(
    acidac,
    config.acidac
  );

  sendJSON(200, response);
}

// ==========================================================
// 24. ADVANCED SETTINGS - GET
// ==========================================================

void handleGetConfiguration() {

  if (!authenticateAdmin()) {
    return;
  }

  StaticJsonDocument<2048> response;

  response["success"] = true;

  response["tank_shape"] =
    config.tankShape == CYLINDRICAL
    ? "cylindrical"
    : "rectangular";

  response["tank_height_cm"] =
    config.tankHeightCM;

  response["tank_radius_cm"] =
    config.tankRadiusCM;

  response["tank_length_cm"] =
    config.tankLengthCM;

  response["tank_width_cm"] =
    config.tankWidthCM;

  response["sensor_bottom_distance_cm"] =
    config.sensorBottomDistanceCM;

  response["full_threshold_percent"] =
    config.fullThresholdPercent;

  response["minimum_water_change_l"] =
    config.minimumWaterChangeL;

  response["refill_hours"] =
    config.refillHours;

  response["recheck_minutes"] = 30;

  response["wifi_ssid"] =
    config.wifiSSID;

  response["hotspot_ssid"] =
    config.hotspotSSID;

  response["admin_username"] =
    config.adminUsername;

  response["compatibility_confirmed"] =
    config.compatibilityConfirmed;

  response["automatic_dosing_enabled"] =
    config.automaticDosingEnabled;

  JsonObject vazz =
    response.createNestedObject("vazz");

  JsonObject acidac =
    response.createNestedObject("acidac");

  addMedicineStatus(vazz, config.vazz);

  addMedicineStatus(acidac, config.acidac);

  sendJSON(200, response);
}

// ==========================================================
// 25. ADVANCED SETTINGS - UPDATE
// ==========================================================

void updateMedicineSettings(
  MedicineConfig &medicine,
  JsonObjectConst object
) {

  if (object.containsKey("pump_flow_ml_min")) {

    medicine.pumpFlowMLPerMinute =
      object["pump_flow_ml_min"].as<float>();
  }

  if (
    object.containsKey(
      "expected_daily_consumption_ml"
    )
  ) {

    medicine.expectedDailyConsumptionML =
      object[
        "expected_daily_consumption_ml"
      ].as<float>();
  }

  if (
    object.containsKey(
      "maximum_daily_dose_ml"
    )
  ) {

    medicine.maximumDailyDoseML =
      object[
        "maximum_daily_dose_ml"
      ].as<float>();
  }
}

void handleUpdateConfiguration() {

  if (
    !authenticateAdmin() ||
    !requireIdleController()
  ) {

    return;
  }

  StaticJsonDocument<3072> request;

  if (!readJSON(request)) {
    return;
  }

  SystemConfig oldConfig = config;

  if (request.containsKey("tank_shape")) {

    String shape =
      request["tank_shape"].as<String>();

    if (shape == "cylindrical") {

      config.tankShape = CYLINDRICAL;

    } else if (shape == "rectangular") {

      config.tankShape = RECTANGULAR;

    } else {

      sendResult(
        400,
        false,
        "Invalid tank shape"
      );

      return;
    }
  }

  if (request.containsKey("tank_height_cm")) {

    config.tankHeightCM =
      request["tank_height_cm"].as<float>();
  }

  if (request.containsKey("tank_radius_cm")) {

    config.tankRadiusCM =
      request["tank_radius_cm"].as<float>();
  }

  if (request.containsKey("tank_length_cm")) {

    config.tankLengthCM =
      request["tank_length_cm"].as<float>();
  }

  if (request.containsKey("tank_width_cm")) {

    config.tankWidthCM =
      request["tank_width_cm"].as<float>();
  }

  if (
    request.containsKey(
      "sensor_bottom_distance_cm"
    )
  ) {

    config.sensorBottomDistanceCM =
      request[
        "sensor_bottom_distance_cm"
      ].as<float>();
  }

  if (
    request.containsKey(
      "full_threshold_percent"
    )
  ) {

    config.fullThresholdPercent =
      request[
        "full_threshold_percent"
      ].as<float>();
  }

  if (
    request.containsKey(
      "minimum_water_change_l"
    )
  ) {

    config.minimumWaterChangeL =
      request[
        "minimum_water_change_l"
      ].as<float>();
  }

  if (request.containsKey("refill_hours")) {

    int hours =
      request["refill_hours"].as<int>();

    if (hours < 1 || hours > 168) {

      config = oldConfig;

      sendResult(
        400,
        false,
        "Invalid refill interval"
      );

      return;
    }

    config.refillHours = hours;
  }

  if (
    request.containsKey(
      "compatibility_confirmed"
    )
  ) {

    config.compatibilityConfirmed =
      request[
        "compatibility_confirmed"
      ].as<bool>();
  }

  if (request["vazz"].is<JsonObject>()) {

    updateMedicineSettings(
      config.vazz,
      request["vazz"].as<JsonObjectConst>()
    );
  }

  if (request["acidac"].is<JsonObject>()) {

    updateMedicineSettings(
      config.acidac,
      request["acidac"].as<JsonObjectConst>()
    );
  }

  // Allow staged configuration before medicine
  // concentration is entered in the medicine tabs.

  bool dimensionsValid =
    validRange(config.tankHeightCM, 5, 380) &&
    validRange(
      config.sensorBottomDistanceCM,
      config.tankHeightCM + 2,
      400
    ) &&
    validRange(
      config.fullThresholdPercent,
      90,
      100
    ) &&
    validRange(
      config.minimumWaterChangeL,
      0.01f,
      1000
    );

  if (config.tankShape == CYLINDRICAL) {

    dimensionsValid &=
      validRange(
        config.tankRadiusCM,
        1,
        1000
      );

  } else {

    dimensionsValid &=
      validRange(
        config.tankLengthCM,
        1,
        2000
      ) &&
      validRange(
        config.tankWidthCM,
        1,
        2000
      );
  }

  bool calibrationValid =
    validRange(
      config.vazz.pumpFlowMLPerMinute,
      0,
      100000
    ) &&
    validRange(
      config.acidac.pumpFlowMLPerMinute,
      0,
      100000
    ) &&
    validRange(
      config.vazz.expectedDailyConsumptionML,
      0,
      10000000
    ) &&
    validRange(
      config.acidac.expectedDailyConsumptionML,
      0,
      10000000
    ) &&
    validRange(
      config.vazz.maximumDailyDoseML,
      0,
      10000000
    ) &&
    validRange(
      config.acidac.maximumDailyDoseML,
      0,
      10000000
    );

  if (
    !dimensionsValid ||
    !calibrationValid
  ) {

    config = oldConfig;

    sendResult(
      400,
      false,
      "Invalid configuration values"
    );

    return;
  }

  config.configurationComplete =
    validateConfiguration();

  config.automaticDosingEnabled = false;

  configurationFault = false;

  runtimeLimitFault = false;

  updateTankCapacity();

  sensorError = true;
  sensorFailureCount = 0;
  sensorAlarmLatched = false;

  sensorRecoveryCount = 0;

  if (!savePersistentData()) {

    sendResult(
      500,
      false,
      "Configuration storage failed"
    );

    return;
  }

  writeLog(
    "ADVANCED_SETTINGS_UPDATED",
    "Tank capacity L=" +
    String(tankCapacityLitres, 3) +
    "; Refill hours=" +
    String(config.refillHours) +
    "; VAZZ flow=" +
    String(config.vazz.pumpFlowMLPerMinute) +
    "; ACIDAC flow=" +
    String(config.acidac.pumpFlowMLPerMinute)
  );

  sendResult(
    200,
    true,
    "Settings saved. Review and re-enable dosing."
  );
}

// ==========================================================
// 26. MEDICINE CONCENTRATION API
// ==========================================================

void handleMedicineConfiguration(
  MedicineConfig &medicine,
  const String &name
) {

  if (
    !authenticateAdmin() ||
    !requireIdleController()
  ) {

    return;
  }

  StaticJsonDocument<512> request;

  if (!readJSON(request)) {
    return;
  }

  if (
    !request.containsKey(
      "dose_ml_per_litre"
    )
  ) {

    sendResult(
      400,
      false,
      "Medicine concentration required"
    );

    return;
  }

  float concentration =
    request[
      "dose_ml_per_litre"
    ].as<float>();

  if (!validRange(
    concentration,
    0,
    1000
  )) {

    sendResult(
      400,
      false,
      "Invalid medicine concentration"
    );

    return;
  }

  medicine.dosePerLitre = concentration;

  config.automaticDosingEnabled = false;

  config.configurationComplete =
    validateConfiguration();

  if (!savePersistentData()) {

    sendResult(
      500,
      false,
      "Medicine configuration save failed"
    );

    return;
  }

  writeLog(
    name + "_CONCENTRATION_UPDATED",
    "ml/L=" +
    String(concentration, 6)
  );

  sendResult(
    200,
    true,
    "Concentration saved. Review and re-enable dosing."
  );
}

void handleVazzConfiguration() {

  handleMedicineConfiguration(
    config.vazz,
    "VAZZ"
  );
}

void handleAcidacConfiguration() {

  handleMedicineConfiguration(
    config.acidac,
    "ACIDAC"
  );
}

// ==========================================================
// 27. MEDICINE REFILL API
// ==========================================================

void handleMedicineRefill(
  MedicineConfig &medicine,
  const String &name
) {

  if (
    !authenticateAdmin() ||
    !requireIdleController()
  ) {

    return;
  }

  StaticJsonDocument<512> request;

  if (!readJSON(request)) {
    return;
  }

  if (
    !request.containsKey("quantity_ml") ||
    !request.containsKey("mode")
  ) {

    sendResult(
      400,
      false,
      "Quantity and refill mode required"
    );

    return;
  }

  float quantity =
    request["quantity_ml"].as<float>();

  String mode =
    request["mode"].as<String>();

  if (!validRange(
    quantity,
    0,
    10000000
  )) {

    sendResult(
      400,
      false,
      "Invalid refill quantity"
    );

    return;
  }

  float oldStock = medicine.stockML;

  float newStock = oldStock;

  if (mode == "add") {

    newStock += quantity;

  } else if (mode == "replace") {

    newStock = quantity;

  } else {

    sendResult(
      400,
      false,
      "Mode must be add or replace"
    );

    return;
  }

  if (!validRange(
    newStock,
    0,
    10000000
  )) {

    sendResult(
      400,
      false,
      "Stock exceeds supported range"
    );

    return;
  }

  medicine.stockML = newStock;

  if (!savePersistentData()) {

    sendResult(
      500,
      false,
      "Medicine stock save failed"
    );

    return;
  }

  writeLog(
    name + "_STOCK_REFILLED",
    "Mode=" + mode +
    "; Previous ml=" +
    String(oldStock, 3) +
    "; Entered ml=" +
    String(quantity, 3) +
    "; New stock ml=" +
    String(newStock, 3)
  );

  StaticJsonDocument<512> response;

  response["success"] = true;

  response["medicine"] = name;

  response["remaining_stock_ml"] =
    medicine.stockML;

  response["estimated_days_remaining"] =
    calculateRemainingDays(medicine);

  response["low_stock"] =
    medicineLowStock(medicine);

  sendJSON(200, response);
}

void handleVazzRefill() {

  handleMedicineRefill(
    config.vazz,
    "VAZZ"
  );
}

void handleAcidacRefill() {

  handleMedicineRefill(
    config.acidac,
    "ACIDAC"
  );
}

// ==========================================================
// 28. WIFI CONFIGURATION API
// ==========================================================

void handleWiFiConfiguration() {

  if (
    !authenticateAdmin() ||
    !requireIdleController()
  ) {

    return;
  }

  StaticJsonDocument<512> request;

  if (!readJSON(request)) {
    return;
  }

  String ssid =
    request["ssid"] | "";

  String password =
    request["password"] | "";

  if (
    ssid.length() > 32 ||
    password.length() > 64 ||
    (
      password.length() > 0 &&
      password.length() < 8
    )
  ) {

    sendResult(
      400,
      false,
      "Invalid Wi-Fi credentials"
    );

    return;
  }

  copyString(
    config.wifiSSID,
    sizeof(config.wifiSSID),
    ssid
  );

  copyString(
    config.wifiPassword,
    sizeof(config.wifiPassword),
    password
  );

  if (!savePersistentData()) {

    sendResult(
      500,
      false,
      "Wi-Fi settings save failed"
    );

    return;
  }

  writeLog(
    "WIFI_CONFIGURATION_UPDATED",
    "SSID=" + ssid
  );

  sendResult(
    200,
    true,
    "Wi-Fi settings saved. Reconnecting."
  );

  delay(100);

  routerConnected = false;
  routerConnecting = false;

  WiFi.disconnect(false);

  startHotspot();

  if (ssid.length() > 0) {

    beginRouterConnection();

  } else {

    startMDNS();
  }
}

// ==========================================================
// 29. ADMIN PASSWORD CHANGE
// ==========================================================

void handlePasswordChange() {
  if (!authenticateAdmin()) return;
  sendResult(403, false, "Administrator credentials are fixed by firmware");
}

// ==========================================================
// 30. ANDROID CLOCK SYNCHRONIZATION
// ==========================================================

void handleTimeSynchronization() {

  if (
    !authenticateAdmin() ||
    !requireIdleController()
  ) {

    return;
  }

  StaticJsonDocument<512> request;

  if (!readJSON(request)) {
    return;
  }

  uint32_t epoch =
    request["epoch"].as<uint32_t>();

  if (
    epoch < MIN_VALID_EPOCH ||
    epoch > MAX_VALID_EPOCH
  ) {

    sendResult(
      400,
      false,
      "Invalid Unix timestamp"
    );

    return;
  }

  uint32_t previousTime = currentEpoch();

  if (previousTime != 0) {

    int64_t difference =
      (int64_t)epoch - previousTime;

    if (
      difference < -120 ||
      difference > 120
    ) {

      config.automaticDosingEnabled = false;

      runtime.reconciliationRequired = true;

      savePersistentData();
    }
  }

  struct timeval tv;

  tv.tv_sec = epoch;
  tv.tv_usec = 0;

  settimeofday(&tv, nullptr);

  clockValid = true;

  lastClockEpoch = epoch;

  lastClockMillis = millis();

  writeLog(
    "ANDROID_TIME_SYNCHRONIZED",
    "Epoch=" + String(epoch)
  );

  sendResult(
    200,
    true,
    "Controller clock synchronized"
  );
}

// ==========================================================
// 31. AUTOMATIC DOSING ENABLE / DISABLE
// ==========================================================

void handleAutomationControl() {

  if (
    !authenticateAdmin() ||
    !requireIdleController()
  ) {

    return;
  }

  StaticJsonDocument<768> request;

  if (!readJSON(request)) {
    return;
  }

  if (!request["enabled"].is<bool>()) {

    sendResult(
      400,
      false,
      "Enabled boolean required"
    );

    return;
  }

  bool enabled =
    request["enabled"].as<bool>();

  if (!enabled) {

    stopBothPumps();

    config.automaticDosingEnabled = false;

    savePersistentData();

    writeLog(
      "AUTOMATIC_DOSING_DISABLED",
      "Administrator request"
    );

    sendResult(
      200,
      true,
      "Automatic dosing disabled"
    );

    return;
  }

  if (
    !validateConfiguration() ||
    !config.compatibilityConfirmed ||
    sensorError ||
    storageFault ||
    !clockValid ||
    runtime.reconciliationRequired
  ) {

    sendResult(
      409,
      false,
      "Resolve safety conditions before enabling"
    );

    return;
  }

  if (!updateWaterMeasurement()) {

    sendResult(
      409,
      false,
      "Water measurement unavailable"
    );

    return;
  }

  String baselineMode =
    request["baseline_mode"] | "";

  if (
    baselineMode == "untreated_water" &&
    request["confirm_untreated_water"] == true
  ) {

    runtime.baselineEstablished = false;

    runtime.previousWaterLitres = 0;

    writeLog(
      "UNTREATED_WATER_CONFIRMED",
      "Administrator confirmation"
    );

  } else if (
    baselineMode == "existing_water"
  ) {

    runtime.baselineEstablished = true;

    runtime.previousWaterLitres =
      waterLitres;

  } else if (
    baselineMode == "preserve" &&
    runtime.baselineEstablished
  ) {

    // Keep previously established water baseline.

  } else {

    sendResult(
      400,
      false,
      "Valid water baseline mode required"
    );

    return;
  }

  uint32_t now = currentEpoch();

  uint32_t firstTrigger =
    request["first_trigger_epoch"] | now;

  if (
    firstTrigger < now ||
    firstTrigger > MAX_VALID_EPOCH -
      refillIntervalSeconds()
  ) {

    sendResult(
      400,
      false,
      "Invalid first trigger time"
    );

    return;
  }

  runtime.originalTriggerTime =
    firstTrigger;

  runtime.nextStandardTrigger =
    firstTrigger;

  runtime.nextTriggerTime =
    firstTrigger;

  runtime.scheduleMode =
    STANDARD_MODE;

  config.configurationComplete = true;

  config.automaticDosingEnabled = true;

  configurationFault = false;

  runtimeLimitFault = false;

  if (!savePersistentData()) {

    config.automaticDosingEnabled = false;

    sendResult(
      500,
      false,
      "Automation state save failed"
    );

    return;
  }

  writeLog(
    "AUTOMATIC_DOSING_ENABLED",
    "First trigger=" +
    String(firstTrigger) +
    "; Baseline mode=" +
    baselineMode
  );

  sendResult(
    200,
    true,
    "Automatic dosing enabled"
  );
}

// ==========================================================
// 32. INTERRUPTED DOSING RECOVERY
// ==========================================================

void handleReconciliation() {

  if (
    !authenticateAdmin() ||
    !requireIdleController()
  ) {

    return;
  }

  StaticJsonDocument<1024> request;

  if (!readJSON(request)) {
    return;
  }

  if (
    request["confirm_manual_review"] != true ||
    request["confirm_water_safe"] != true
  ) {

    sendResult(
      400,
      false,
      "Manual review and water safety confirmation required"
    );

    return;
  }

  if (
    !request.containsKey("vazz_stock_ml") ||
    !request.containsKey("acidac_stock_ml") ||
    !request.containsKey("vazz_dispensed_today_ml") ||
    !request.containsKey("acidac_dispensed_today_ml")
  ) {

    sendResult(
      400,
      false,
      "Corrected stock and daily totals required"
    );

    return;
  }

  float vazzStock =
    request["vazz_stock_ml"].as<float>();

  float acidacStock =
    request["acidac_stock_ml"].as<float>();

  float vazzToday =
    request[
      "vazz_dispensed_today_ml"
    ].as<float>();

  float acidacToday =
    request[
      "acidac_dispensed_today_ml"
    ].as<float>();

  if (
    !validRange(vazzStock, 0, 10000000) ||
    !validRange(acidacStock, 0, 10000000) ||
    !validRange(vazzToday, 0, 10000000) ||
    !validRange(acidacToday, 0, 10000000)
  ) {

    sendResult(
      400,
      false,
      "Invalid reconciliation quantities"
    );

    return;
  }

  if (!updateWaterMeasurement()) {

    sendResult(
      409,
      false,
      "Valid water measurement required"
    );

    return;
  }

  config.vazz.stockML = vazzStock;
  config.acidac.stockML = acidacStock;

  config.vazz.dispensedTodayML =
    vazzToday;

  config.acidac.dispensedTodayML =
    acidacToday;

  runtime.transactionPending = false;

  runtime.reconciliationRequired = false;

  runtime.pendingVazzML = 0;
  runtime.pendingAcidacML = 0;

  runtime.pendingWaterLitres = 0;

  runtime.previousWaterLitres =
    waterLitres;

  runtime.baselineEstablished = true;

  config.automaticDosingEnabled = false;

  runtimeLimitFault = false;

  medicineShortage = false;

  if (!savePersistentData()) {

    sendResult(
      500,
      false,
      "Recovery state save failed"
    );

    return;
  }

  writeLog(
    "MANUAL_RECONCILIATION_COMPLETED",
    "VAZZ stock=" +
    String(vazzStock, 3) +
    "; ACIDAC stock=" +
    String(acidacStock, 3) +
    "; VAZZ today=" +
    String(vazzToday, 3) +
    "; ACIDAC today=" +
    String(acidacToday, 3)
  );

  updateErrorLED();

  sendResult(
    200,
    true,
    "Recovery completed. Re-enable dosing manually."
  );
}

// ==========================================================
// 33. ALERTS API
// ==========================================================

void handleAlerts() {

  if (!authenticateAdmin()) {
    return;
  }

  StaticJsonDocument<2048> response;

  response["success"] = true;

  JsonArray alerts =
    response.createNestedArray("alerts");

  if (sensorError) {

    JsonObject alert =
      alerts.createNestedObject();

    alert["code"] = "SENSOR_ERROR";

    alert["severity"] = "critical";

    alert["message"] =
      "Ultrasonic sensor unavailable. Dosing stopped.";
  }

  if (medicineShortage) {

    JsonObject alert =
      alerts.createNestedObject();

    alert["code"] = "MEDICINE_SHORTAGE";

    alert["severity"] = "critical";

    alert["message"] =
      "Insufficient medicine. Both pumps blocked.";
  }

  if (medicineLowStock(config.vazz)) {

    JsonObject alert =
      alerts.createNestedObject();

    alert["code"] = "VAZZ_LOW_STOCK";

    alert["severity"] = "warning";

    alert["days_remaining"] =
      calculateRemainingDays(config.vazz);

    alert["message"] =
      "VAZZ may last approximately " +
      String(
        calculateRemainingDays(config.vazz),
        1
      ) +
      " days.";
  }

  if (medicineLowStock(config.acidac)) {

    JsonObject alert =
      alerts.createNestedObject();

    alert["code"] = "ACIDAC_LOW_STOCK";

    alert["severity"] = "warning";

    alert["days_remaining"] =
      calculateRemainingDays(config.acidac);

    alert["message"] =
      "ACIDAC may last approximately " +
      String(
        calculateRemainingDays(config.acidac),
        1
      ) +
      " days.";
  }

  if (storageFault) {

    JsonObject alert =
      alerts.createNestedObject();

    alert["code"] = "STORAGE_ERROR";

    alert["severity"] = "critical";

    alert["message"] =
      "Storage fault. Automatic dosing blocked.";
  }

  if (!clockValid) {

    JsonObject alert =
      alerts.createNestedObject();

    alert["code"] = "CLOCK_NOT_SYNCHRONIZED";

    alert["severity"] = "warning";

    alert["message"] =
      "Synchronize time using Android application.";
  }

  if (runtime.reconciliationRequired) {

    JsonObject alert =
      alerts.createNestedObject();

    alert["code"] = "MANUAL_REVIEW_REQUIRED";

    alert["severity"] = "critical";

    alert["message"] =
      "Interrupted dosing or clock change requires review.";
  }

  if (runtimeLimitFault) {

    JsonObject alert =
      alerts.createNestedObject();

    alert["code"] = "DOSING_LIMIT_REACHED";

    alert["severity"] = "critical";

    alert["message"] =
      "Pump runtime or daily medicine limit exceeded.";
  }

  if (!config.configurationComplete) {

    JsonObject alert =
      alerts.createNestedObject();

    alert["code"] = "CONFIGURATION_REQUIRED";

    alert["severity"] = "warning";

    alert["message"] =
      "Complete advanced settings and medicine settings.";
  }

  sendJSON(200, response);
}

// ==========================================================
// 34. LOG FILE LIST API
// ==========================================================

void handleLogList() {

  if (
    !authenticateAdmin() ||
    !requireIdleController()
  ) {

    return;
  }

  if (!sdAvailable) {

    sendResult(
      503,
      false,
      "SD card unavailable"
    );

    return;
  }

  uint32_t offset = 0;

  if (server.hasArg("offset")) {

    offset =
      server.arg("offset").toInt();
  }

  File directory = SD.open("/logs");

  if (!directory || !directory.isDirectory()) {

    sendResult(
      500,
      false,
      "Log directory unavailable"
    );

    return;
  }

  StaticJsonDocument<4096> response;

  response["success"] = true;

  JsonArray files =
    response.createNestedArray("files");

  uint32_t index = 0;
  uint32_t count = 0;

  bool more = false;

  File file = directory.openNextFile();

  while (file) {

    if (!file.isDirectory()) {

      if (index >= offset) {

        if (count >= 20) {

          more = true;

          file.close();

          break;
        }

        String name = file.name();

        int slash = name.lastIndexOf('/');

        if (slash >= 0) {

          name = name.substring(slash + 1);
        }

        JsonObject item =
          files.createNestedObject();

        item["name"] = name;
        item["size"] = file.size();

        count++;
      }

      index++;
    }

    file.close();

    yield();

    file = directory.openNextFile();
  }

  directory.close();

  response["has_more"] = more;

  response["next_offset"] =
    offset + count;

  sendJSON(200, response);
}

// ==========================================================
// 35. LOG SYNCHRONIZATION AND DOWNLOAD
// ==========================================================

bool validLogFilename(const String &name) {

  if (
    name.length() == 0 ||
    name.length() > 40 ||
    !name.endsWith(".csv")
  ) {

    return false;
  }

  for (
    unsigned int i = 0;
    i < name.length();
    i++
  ) {

    char c = name[i];

    if (
      !isalnum((unsigned char)c) &&
      c != '_' &&
      c != '-' &&
      c != '.'
    ) {

      return false;
    }
  }

  return name.indexOf("..") < 0;
}

void handleLogDownload() {

  if (
    !authenticateAdmin() ||
    !requireIdleController()
  ) {

    return;
  }

  if (!sdAvailable) {

    sendResult(
      503,
      false,
      "SD card unavailable"
    );

    return;
  }

  String name = server.arg("file");

  if (!validLogFilename(name)) {

    sendResult(
      400,
      false,
      "Invalid log filename"
    );

    return;
  }

  String path =
    "/logs/" + name;

  File file = SD.open(
    path.c_str(),
    FILE_READ
  );

  if (!file) {

    sendResult(
      404,
      false,
      "Log file not found"
    );

    return;
  }

  uint32_t offset = 0;

  if (server.hasArg("offset")) {

    offset =
      server.arg("offset").toInt();
  }

  uint32_t fileSize = file.size();

  if (offset > fileSize) {

    file.close();

    sendResult(
      416,
      false,
      "Invalid log offset"
    );

    return;
  }

  if (!file.seek(offset)) {

    file.close();

    sendResult(
      500,
      false,
      "Unable to seek log file"
    );

    return;
  }

  char buffer[LOG_CHUNK_SIZE + 1];

  size_t bytesRead = file.read(
    (uint8_t *)buffer,
    LOG_CHUNK_SIZE
  );

  buffer[bytesRead] = '\0';

  file.close();

  StaticJsonDocument<3072> response;

  response["success"] = true;

  response["filename"] = name;

  response["offset"] = offset;

  response["bytes_read"] = bytesRead;

  response["next_offset"] =
    offset + bytesRead;

  response["file_size"] = fileSize;

  response["completed"] =
    offset + bytesRead >= fileSize;

  response["data"] = buffer;

  sendJSON(200, response);
}

void handleLogSyncCompleted() {

  if (!authenticateAdmin()) {
    return;
  }

  writeLog(
    "ANDROID_LOG_SYNC_COMPLETED",
    "Client IP=" +
    server.client().remoteIP().toString()
  );

  sendResult(
    200,
    true,
    "Log synchronization recorded"
  );
}

// ==========================================================
// 36. EMERGENCY STOP API
// ==========================================================

void handleEmergencyStop() {

  if (!authenticateAdmin()) {
    return;
  }

  config.automaticDosingEnabled = false;

  abortDosing(
    "Administrator emergency stop"
  );

  savePersistentData();

  sendResult(
    200,
    true,
    "Both pumps stopped"
  );
}

// ==========================================================
// 37. REGISTER HTTP ENDPOINTS
// ==========================================================
void initializeWebServer() {

  server.collectHeaders("Authorization");

  // Public website: identification only.

  server.on(
    "/",
    HTTP_GET,
    handleIdentificationWebsite
  );

  // Administrator authentication.

  server.on(
    "/api/login",
    HTTP_POST,
    handleLogin
  );
  server.on(
    "/api/admin/password",
    HTTP_POST,
    handlePasswordChange
  );

  // Dashboard.

  server.on(
    "/api/status",
    HTTP_GET,
    handleStatus
  );

  server.on(
    "/api/alerts",
    HTTP_GET,
    handleAlerts
  );

  server.on(
    "/api/errors",
    HTTP_GET,
    handleAlerts
  );

  // Advanced settings.

  server.on(
    "/api/config",
    HTTP_GET,
    handleGetConfiguration
  );

  server.on(
    "/api/config",
    HTTP_POST,
    handleUpdateConfiguration
  );

  // VAZZ medicine tab.

  server.on(
    "/api/medicine/vazz",
    HTTP_POST,
    handleVazzConfiguration
  );

  server.on(
    "/api/medicine/vazz/refill",
    HTTP_POST,
    handleVazzRefill
  );

  // ACIDAC medicine tab.

  server.on(
    "/api/medicine/acidac",
    HTTP_POST,
    handleAcidacConfiguration
  );

  server.on(
    "/api/medicine/acidac/refill",
    HTTP_POST,
    handleAcidacRefill
  );

  // Network and clock configuration.

  server.on(
    "/api/wifi",
    HTTP_POST,
    handleWiFiConfiguration
  );

  server.on(
    "/api/time",
    HTTP_POST,
    handleTimeSynchronization
  );

  // Automation control.

  server.on(
    "/api/automation",
    HTTP_POST,
    handleAutomationControl
  );

  server.on(
    "/api/pump/stop",
    HTTP_POST,
    handleEmergencyStop
  );

  server.on(
    "/api/recovery",
    HTTP_POST,
    handleReconciliation
  );

  // SD card logs.

  server.on(
    "/api/logs",
    HTTP_GET,
    handleLogList
  );

  server.on(
    "/api/logs/download",
    HTTP_GET,
    handleLogDownload
  );

  server.on(
    "/api/logs/sync-completed",
    HTTP_POST,
    handleLogSyncCompleted
  );

  server.onNotFound([]() {

    sendResult(
      404,
      false,
      "Endpoint not found"
    );
  });

  server.begin();

  writeLog(
    "HTTP_SERVER_STARTED",
    "Port 80"
  );
}

// ==========================================================
// 38. HARDWARE INITIALIZATION
// ==========================================================

void initializeRelayOutputs() {
  digitalWrite(RELAY_PUMP1, RELAY_OFF);
  digitalWrite(RELAY_PUMP2, RELAY_OFF);

  pinMode(RELAY_PUMP1, OUTPUT);
  pinMode(RELAY_PUMP2, OUTPUT);

  digitalWrite(RELAY_PUMP1, RELAY_OFF);
  digitalWrite(RELAY_PUMP2, RELAY_OFF);
}

void initializeHardware() {

  digitalWrite(TRIG_PIN, LOW);

  pinMode(TRIG_PIN, OUTPUT);
  pinMode(ECHO_PIN, INPUT);

  digitalWrite(ERROR_LED, LED_OFF);

  pinMode(ERROR_LED, OUTPUT);

  pinMode(SD_CS, OUTPUT);

  digitalWrite(SD_CS, HIGH);
}

// ==========================================================
// 39. POWER FAILURE RECOVERY
// ==========================================================

void recoverSystemState() {

  stopBothPumps();

  if (
    runtime.transactionPending ||
    runtime.reconciliationRequired
  ) {

    config.automaticDosingEnabled = false;

    runtime.reconciliationRequired = true;

    savePersistentData();

    writeLog(
      "INTERRUPTED_DOSING_DETECTED",
      "Manual reconciliation required"
    );

  } else {

    writeLog(
      "SYSTEM_STATE_RESTORED",
      "Configuration, stock and schedule restored"
    );
  }

  // No dosing occurs until the clock is synchronized.
  // Missed schedules are not replayed individually.

  clockValid = false;

  sensorError = true;
  sensorFailureCount = 0;
  sensorAlarmLatched = false;

  sensorRecoveryCount = 0;

  updateErrorLED();
}

// ==========================================================
// 40. SETUP
// ==========================================================

void setup() {
  Serial.begin(115200);
  initializeRelayOutputs();
  initializeHardware();

  Serial.print("Reset Reason: ");
Serial.println(ESP.getResetReason());

  delay(100);

  Serial.println();
  Serial.println("======================================");
  Serial.println(" SMART DUAL MEDICINE DOSING SYSTEM");
  Serial.println("======================================");

  Serial.println("Controller: ESP8266 NodeMCU");

  Serial.println("Pump 1: VAZZ");
  Serial.println("Pump 2: ACIDAC");

  Serial.println(
    "Device ID: " + deviceID()
  );

  // Migrate saved credentials to fixed firmware presets without clearing stock or settings.
  loadPersistentData();
  enforcePresetCredentials();

  initializeSD();

  updateTankCapacity();

  recoverSystemState();

  initializeWiFi();

  initializeWebServer();

  writeLog(
    "SYSTEM_STARTED",
    "Firmware version 1.1.0"
  );

  Serial.println();
  Serial.println("System initialization complete.");

  Serial.println(
    "Hotspot SSID: " +
    String(config.hotspotSSID)
  );

  Serial.println(
    "Hotspot address: 192.168.4.1"
  );

  Serial.println(
    "Local hostname: agridose.local"
  );

  Serial.println(
    "Waiting for valid sensor and clock."
  );

  initialBoot = false;
}

// ==========================================================
// 41. MAIN LOOP
// ==========================================================

void loop() {
  handlePumpOperation();

  // Keep safety, networking, and the emergency-stop endpoint serviced while
  // either pump is running.  Sensor reads are skipped close to a pump
  // deadline because the filtered HC-SR04 sample can take about 300 ms.
  if (!pumpsBusy()) {
    handleSensorMonitoring();
  } else {
    int32_t remaining = (int32_t)(pumpDeadlineMS - millis());
    if (remaining > 600 || pumpState == PUMP_WAITING) {
      handleSensorMonitoring();
    }
  }

  handleClock();
  handleWiFi();
  if (!pumpsBusy()) handleAutomaticDosing();
  server.handleClient();
  if (mdnsStarted) MDNS.update();
  updateErrorLED();
  yield();
}

