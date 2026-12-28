#line 1 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\Relay_Hardware_Diagnostic\\Relay_Hardware_Diagnostic.ino"
/*
 * AgriDose relay hardware diagnostic
 * Board: NodeMCU 1.0 (ESP-12E Module)
 *
 * Test with both medicine pumps disconnected. This sketch tests only the
 * ESP8266 output command and readback; it cannot prove the relay contacts
 * physically opened or closed.
 */

#include <Arduino.h>

#define RELAY_PUMP1 D0  // GPIO16 / VAZZ
#define RELAY_PUMP2 D4  // GPIO2 / ACIDAC

const unsigned long MAX_TEST_MS = 2000UL;
unsigned long testDeadline = 0;

#line 18 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\Relay_Hardware_Diagnostic\\Relay_Hardware_Diagnostic.ino"
void allOff();
#line 24 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\Relay_Hardware_Diagnostic\\Relay_Hardware_Diagnostic.ino"
void printStatus();
#line 31 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\Relay_Hardware_Diagnostic\\Relay_Hardware_Diagnostic.ino"
void startTest(uint8_t pumpPin);
#line 39 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\Relay_Hardware_Diagnostic\\Relay_Hardware_Diagnostic.ino"
void setup();
#line 55 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\Relay_Hardware_Diagnostic\\Relay_Hardware_Diagnostic.ino"
void loop();
#line 18 "C:\\Users\\mryog\\Downloads\\AgriDose_Complete_V11\\Relay_Hardware_Diagnostic\\Relay_Hardware_Diagnostic.ino"
void allOff() {
  digitalWrite(RELAY_PUMP1, LOW);
  digitalWrite(RELAY_PUMP2, LOW);
  testDeadline = 0;
}

void printStatus() {
  Serial.print("GPIO16_READBACK=");
  Serial.print(digitalRead(RELAY_PUMP1));
  Serial.print("; GPIO2_READBACK=");
  Serial.println(digitalRead(RELAY_PUMP2));
}

void startTest(uint8_t pumpPin) {
  allOff();
  digitalWrite(pumpPin, HIGH);
  testDeadline = millis() + MAX_TEST_MS;
  Serial.println(pumpPin == RELAY_PUMP1 ? "P1_ON_MAX_2_SECONDS" : "P2_ON_MAX_2_SECONDS");
  printStatus();
}

void setup() {
  Serial.begin(115200);

  // Set latches LOW before and after OUTPUT mode. GPIO2 can still be HIGH
  // during ESP8266 ROM boot before this code begins.
  digitalWrite(RELAY_PUMP1, LOW);
  digitalWrite(RELAY_PUMP2, LOW);
  pinMode(RELAY_PUMP1, OUTPUT);
  pinMode(RELAY_PUMP2, OUTPUT);
  allOff();

  Serial.println("RELAY_DIAGNOSTIC_READY");
  Serial.println("Commands: OFF, P1, P2, STATUS");
  printStatus();
}

void loop() {
  if (testDeadline != 0 && (int32_t)(millis() - testDeadline) >= 0) {
    allOff();
    Serial.println("TEST_TIMEOUT_ALL_OFF");
    printStatus();
  }

  if (Serial.available()) {
    String command = Serial.readStringUntil('\n');
    command.trim();
    command.toUpperCase();

    if (command == "OFF") {
      allOff();
      Serial.println("ALL_OFF");
      printStatus();
    } else if (command == "P1") {
      startTest(RELAY_PUMP1);
    } else if (command == "P2") {
      startTest(RELAY_PUMP2);
    } else if (command == "STATUS") {
      printStatus();
    } else if (command.length() > 0) {
      Serial.println("UNKNOWN_COMMAND");
    }
  }

  yield();
}

