#include <Arduino.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <Preferences.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include "secrets.h"

// Toggle true for Wokwi DHT22 simulation; false for physical SHT31 hardware
#define USE_WOKWI_DHT22 false

#if USE_WOKWI_DHT22
  #include <DHT.h>
  DHT dht(4, DHT22);
#else
  #include <Wire.h>
  #include <Adafruit_SHT31.h>
  Adafruit_SHT31 sht31 = Adafruit_SHT31();
#endif

// MQTT Topics
const char* topic_temp       = "rhome/furnace/temp_f";
const char* topic_state      = "rhome/furnace/heat_state";
const char* topic_target     = "rhome/furnace/set_target";
const char* topic_target_pub = "rhome/furnace/target_f";   // Status OUT (retained)
const char* topic_wall_state = "rhome/furnace/wall_stat";  // Status OUT (retained: "ON" / "OFF")
const char* topic_mode_set   = "rhome/furnace/set_mode";   // Command IN ("auto", "ignore", "wall_only")
const char* topic_mode_pub   = "rhome/furnace/mode";       // Status OUT (retained)
const char* topic_debug      = "rhome/furnace/debug";      // Debug/boot events OUT

const int RELAY_PIN = 18;
const int WALL_STAT_PIN = 27;
const unsigned long WALL_DEBOUNCE_MS = 150;
const int SENSOR_FAIL_THRESHOLD = 25; // ~5 seconds (25 loops * 200ms) before tripping failsafe

// Set true for physical relay with LOW jumper; false for Wokwi simulator relay
#if USE_WOKWI_DHT22
  const bool RELAY_ACTIVE_LOW = false;
  const unsigned long MIN_SWITCH_MS = 10000; // 10 seconds for quick testing in Wokwi
#else
  const bool RELAY_ACTIVE_LOW = false; // Set to true if using a physical relay with LOW jumper
  const unsigned long MIN_SWITCH_MS = 300000; // 5 minutes for real furnace
#endif 

float targetTempF = 60.0;
const float HYSTERESIS = 0.5;
String controlMode = "auto";

bool heatOn = false;
bool hasSwitched = false;
bool wallCalling = false;
bool rawWallCalling = false;
float lastGoodTempF = NAN;
int consecutiveSensorFails = 0;
bool sensorInFailsafe = false;

unsigned long lastWallEdgeMs = 0;
unsigned long lastSwitchTime = 0;
unsigned long lastMqttPub = 0;
unsigned long lastMqttAttempt = 0;
unsigned long lastFailsafeLog = 0;
esp_reset_reason_t bootResetReason = ESP_RST_UNKNOWN;
bool bootDebugPublished = false;

WiFiClient espClient;
PubSubClient client(espClient);
Preferences prefs;

const char* resetReasonToString(esp_reset_reason_t reason) {
  switch (reason) {
    case ESP_RST_UNKNOWN:   return "UNKNOWN";
    case ESP_RST_POWERON:   return "POWERON";
    case ESP_RST_EXT:       return "EXT";
    case ESP_RST_SW:        return "SW";
    case ESP_RST_PANIC:     return "PANIC";
    case ESP_RST_INT_WDT:   return "INT_WDT";
    case ESP_RST_TASK_WDT:  return "TASK_WDT";
    case ESP_RST_WDT:       return "WDT";
    case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
    case ESP_RST_BROWNOUT:  return "BROWNOUT";
    case ESP_RST_SDIO:      return "SDIO";
    default:                return "OTHER";
  }
}

bool isValidMode(const String& mode) {
  return mode == "auto" || mode == "ignore" || mode == "wall_only";
}

float readTemperatureF() {
#if USE_WOKWI_DHT22
  return dht.readTemperature(true);
#else
  for (int attempt = 0; attempt < 3; attempt++) {
    float tempC = sht31.readTemperature();
    if (!isnan(tempC)) {
      float f = tempC * 1.8f + 32.0f;
      if (f >= 35.0f && f <= 105.0f) {
        return f;
      }
    }
    delay(15); // Brief pause to let transient I2C/EMI noise clear
  }
  // Re-initialize I2C bus if all 3 attempts failed
  Wire.begin(21, 22);
  Wire.setClock(50000);
  Wire.setTimeOut(50);
  sht31.begin(0x44);
  return NAN;
#endif
}

void setRelay(bool turnOn) {
  if (heatOn == turnOn) return;
  heatOn = turnOn;
  hasSwitched = true;
  lastSwitchTime = millis();
  digitalWrite(RELAY_PIN, (RELAY_ACTIVE_LOW ? !turnOn : turnOn) ? HIGH : LOW);
  Serial.printf("[RELAY] Heat turned %s\n", heatOn ? "ON" : "OFF");
  if (client.connected()) {
    client.publish(topic_state, heatOn ? "ON" : "OFF", true);
  }
  delay(300); // Allow relay coil / 24VAC inductive switching transient to settle before next I2C read
}

void mqttCallback(char* topic, byte* payload, unsigned int length) {
  String msg;
  msg.reserve(length);
  for (unsigned int i = 0; i < length; i++) {
    msg += (char)payload[i];
  }
  msg.trim();

  String topicStr(topic);
  if (topicStr == topic_target) {
    float newTarget = msg.toFloat();
    if (newTarget >= 45.0 && newTarget <= 80.0 && abs(newTarget - targetTempF) >= 0.05f) {
      targetTempF = newTarget;
      prefs.putFloat("target_f", targetTempF);
      Serial.printf("[MQTT/NVS] Saved new target temp: %.1f F\n", targetTempF);
      if (client.connected()) {
        client.publish(topic_target_pub, String(targetTempF, 1).c_str(), true);
      }
    }
  } else if (topicStr == topic_mode_set) {
    msg.toLowerCase();
    if (isValidMode(msg)) {
      if (msg != controlMode) {
        controlMode = msg;
        prefs.putString("mode", controlMode);
        Serial.printf("[MQTT/NVS] Saved new mode: %s\n", controlMode.c_str());
      }
      if (client.connected()) {
        client.publish(topic_mode_pub, controlMode.c_str(), true);
      }
    } else {
      Serial.printf("[MQTT] Ignored invalid mode '%s' (expected auto, ignore, wall_only)\n", msg.c_str());
    }
  }
}

void reconnectMqtt() {
  if (WiFi.status() != WL_CONNECTED || client.connected()) return;
  if (millis() - lastMqttAttempt < 5000) return; // Wait 5s between retries
  lastMqttAttempt = millis();

  Serial.printf("[MQTT] Connecting to %s...\n", MQTT_SERVER);
  String clientId = "ESP32-Furnace-" + String((uint32_t)ESP.getEfuseMac(), HEX);
  bool connected = false;

  if (strlen(MQTT_USER) > 0) {
    connected = client.connect(clientId.c_str(), MQTT_USER, MQTT_PASSWORD);
  } else {
    connected = client.connect(clientId.c_str());
  }

  if (connected) {
    Serial.println("[MQTT] Connected");
    client.subscribe(topic_target);
    client.subscribe(topic_mode_set);
    client.publish(topic_state, heatOn ? "ON" : "OFF", true);
    client.publish(topic_target_pub, String(targetTempF, 1).c_str(), true);
    client.publish(topic_mode_pub, controlMode.c_str(), true);
    client.publish(topic_wall_state, wallCalling ? "ON" : "OFF", true);

    char debugMsg[64];
    if (!bootDebugPublished) {
      bootDebugPublished = true;
      snprintf(debugMsg, sizeof(debugMsg), "BOOT reason=%d (%s)",
               (int)bootResetReason, resetReasonToString(bootResetReason));
    } else {
      snprintf(debugMsg, sizeof(debugMsg), "MQTT_RECONNECT uptime=%lus", millis() / 1000UL);
    }
    client.publish(topic_debug, debugMsg);
  } else {
    Serial.printf("[MQTT] Failed (rc=%d), retrying in 5s\n", client.state());
  }
}

void setup() {
  Serial.begin(115200);
  bootResetReason = esp_reset_reason();
  Serial.printf("[BOOT] Reset reason: %d (%s)\n",
                (int)bootResetReason, resetReasonToString(bootResetReason));

  prefs.begin("furnace", false); // Namespace "furnace", read/write mode
  targetTempF = prefs.getFloat("target_f", 60.0f); // Defaults to 60.0 if unset
  controlMode = prefs.getString("mode", "auto");
  if (!isValidMode(controlMode)) {
    controlMode = "auto";
  }
  Serial.printf("[NVS] Loaded target temp: %.1f F | mode: %s\n", targetTempF, controlMode.c_str());

  pinMode(RELAY_PIN, OUTPUT);
  digitalWrite(RELAY_PIN, RELAY_ACTIVE_LOW ? HIGH : LOW); // Ensure OFF at boot

  pinMode(WALL_STAT_PIN, INPUT_PULLUP);
  wallCalling = (digitalRead(WALL_STAT_PIN) == LOW); // LOW = Honeywell closed switch
  rawWallCalling = wallCalling;
  lastWallEdgeMs = millis();
  Serial.printf("[WALL STAT] Initial state: %s\n", wallCalling ? "CALLING" : "IDLE");

  // Watchdog initialization compatible with Arduino-ESP32 2.x and 3.x (pioarduino)
#if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
  esp_task_wdt_config_t wdt_config = {
    .timeout_ms = 15000,
    .idle_core_mask = 0,
    .trigger_panic = true
  };
  esp_task_wdt_reconfigure(&wdt_config);
#else
  esp_task_wdt_init(15, true);
#endif
  esp_task_wdt_add(NULL);

#if USE_WOKWI_DHT22
  dht.begin();
#else
  Wire.begin(21, 22);
  Wire.setClock(50000); // 50kHz for stronger noise immunity over jumper wires
  Wire.setTimeOut(50);  // 50ms I2C timeout to prevent bus lockups
  if (!sht31.begin(0x44)) {
    Serial.println("[ERROR] SHT31 not found at 0x44! Check wiring or try 0x45.");
  }
#endif

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 10000) {
    delay(250);
    esp_task_wdt_reset();
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("\n[WIFI] Connected! IP: %s\n", WiFi.localIP().toString().c_str());
  } else {
    Serial.println("\n[WIFI] Offline boot - running local thermostat fallback");
  }

  // Prevent TCP socket hangs from tripping the watchdog
  espClient.setTimeout(3);
  client.setSocketTimeout(3);
  client.setServer(MQTT_SERVER, MQTT_PORT);
  client.setCallback(mqttCallback);
}

void loop() {
  esp_task_wdt_reset();

  if (!client.connected()) {
    reconnectMqtt();
  }
  client.loop();

  // Read and debounce Honeywell X2P dry-contact wall thermostat input
  bool reading = (digitalRead(WALL_STAT_PIN) == LOW); // LOW = Honeywell closed switch
  if (reading != rawWallCalling) {
    rawWallCalling = reading;
    lastWallEdgeMs = millis();
  }
  if (rawWallCalling != wallCalling && (millis() - lastWallEdgeMs >= WALL_DEBOUNCE_MS)) {
    wallCalling = rawWallCalling;
    Serial.printf("[WALL STAT] Honeywell is %s\n", wallCalling ? "CALLING" : "IDLE");
    if (client.connected()) {
      client.publish(topic_wall_state, wallCalling ? "ON" : "OFF", true);
    }
  }

  float rawTempF = readTemperatureF();
  bool currentReadValid = !isnan(rawTempF) && rawTempF >= 35.0f && rawTempF <= 105.0f;

  if (currentReadValid) {
    if (consecutiveSensorFails > 0 && client.connected() && !sensorInFailsafe) {
      char glitchMsg[64];
      snprintf(glitchMsg, sizeof(glitchMsg), "SENSOR transient glitch recovered (fails=%d)", consecutiveSensorFails);
      client.publish(topic_debug, glitchMsg);
    }
    consecutiveSensorFails = 0;
    lastGoodTempF = rawTempF;

    if (sensorInFailsafe) {
      sensorInFailsafe = false;
      lastFailsafeLog = 0;
      Serial.println("[SENSOR] Recovered from failsafe.");
      if (client.connected()) {
        client.publish(topic_debug, "SENSOR recovered");
      }
    }
  } else {
    consecutiveSensorFails++;
    if (consecutiveSensorFails >= SENSOR_FAIL_THRESHOLD) {
      sensorInFailsafe = true;
      if (lastFailsafeLog == 0 || millis() - lastFailsafeLog >= 10000) {
        lastFailsafeLog = millis();
        char debugMsg[64];
        if (controlMode == "wall_only") {
          Serial.println("[SENSOR] Sustained invalid reading (ignored in wall_only mode)");
          snprintf(debugMsg, sizeof(debugMsg), "SENSOR invalid (wall_only, fails=%d)", consecutiveSensorFails);
        } else {
          Serial.println("[FAILSAFE] Sustained invalid sensor! Disabling ESP heat demand.");
          snprintf(debugMsg, sizeof(debugMsg), "FAILSAFE invalid sensor (fails=%d)", consecutiveSensorFails);
        }
        if (client.connected()) {
          client.publish(topic_debug, debugMsg);
        }
      }
    }
  }

  // Use last good temperature during brief transient glitches until failsafe threshold is reached
  bool sensorUsable = !sensorInFailsafe && !isnan(lastGoodTempF);
  float effectiveTempF = lastGoodTempF;

  // Compute ESP32 SHT31/DHT22 hysteresis demand
  bool espWantsHeat = false;
  if (sensorUsable) {
    espWantsHeat = heatOn
      ? (effectiveTempF < (targetTempF + HYSTERESIS))
      : (effectiveTempF <= (targetTempF - HYSTERESIS));
  }

  // Determine desired heat state based on selected mode
  bool wantHeat = false;
  if (controlMode == "ignore") {
    wantHeat = espWantsHeat;
  } else if (controlMode == "wall_only") {
    wantHeat = wallCalling;
  } else { // "auto" (SHT31 target OR Honeywell backup/boost)
    wantHeat = espWantsHeat || wallCalling;
  }

  // Immediate shutoff only after sustained sensor failsafe; otherwise obey anti-short-cycle
  bool sensorFailsafeOff = sensorInFailsafe && (controlMode != "wall_only") && !wantHeat && heatOn;
  bool canSwitch = !hasSwitched || (millis() - lastSwitchTime >= MIN_SWITCH_MS);
  if (wantHeat != heatOn && (sensorFailsafeOff || canSwitch)) {
    setRelay(wantHeat);
  }

  // Publish telemetry every 10 seconds
  if (millis() - lastMqttPub >= 10000) {
    lastMqttPub = millis();
    if (sensorUsable) {
      Serial.printf("Temp: %.1f F | Target: %.1f F | Mode: %s | Wall: %s | Heat: %s\n",
                    effectiveTempF, targetTempF, controlMode.c_str(),
                    wallCalling ? "ON" : "OFF", heatOn ? "ON" : "OFF");
      if (client.connected()) {
        client.publish(topic_temp, String(effectiveTempF, 1).c_str());
      }
    } else {
      Serial.printf("Temp: INVALID | Target: %.1f F | Mode: %s | Wall: %s | Heat: %s\n",
                    targetTempF, controlMode.c_str(),
                    wallCalling ? "ON" : "OFF", heatOn ? "ON" : "OFF");
    }
  }

  delay(200);
}
