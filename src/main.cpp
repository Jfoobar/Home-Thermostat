#include <Arduino.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <Preferences.h>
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
const char* topic_temp   = "rhome/furnace/temp_f";
const char* topic_state  = "rhome/furnace/heat_state";
const char* topic_target = "rhome/furnace/set_target";
const char* topic_target_pub = "rhome/furnace/target_f";   // Status OUT (retained)

const int RELAY_PIN = 18;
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

bool heatOn = false;
unsigned long lastSwitchTime = 0;
unsigned long lastMqttPub = 0;
unsigned long lastMqttAttempt = 0;

WiFiClient espClient;
PubSubClient client(espClient);
Preferences prefs;

void setRelay(bool turnOn) {
  if (heatOn == turnOn) return;
  heatOn = turnOn;
  lastSwitchTime = millis();
  digitalWrite(RELAY_PIN, (RELAY_ACTIVE_LOW ? !turnOn : turnOn) ? HIGH : LOW);
  Serial.printf("[RELAY] Heat turned %s\n", heatOn ? "ON" : "OFF");
  if (client.connected()) {
    client.publish(topic_state, heatOn ? "ON" : "OFF", true);
  }
}

void mqttCallback(char* topic, byte* payload, unsigned int length) {
  String msg;
  msg.reserve(length);
  for (unsigned int i = 0; i < length; i++) {
    msg += (char)payload[i];
  }
  if (String(topic) == topic_target) {
    float newTarget = msg.toFloat();
    if (newTarget >= 45.0 && newTarget <= 80.0 && abs(newTarget - targetTempF) >= 0.05f) {
      targetTempF = newTarget;
      prefs.putFloat("target_f", targetTempF);
      Serial.printf("[MQTT/NVS] Saved new target temp: %.1f F\n", targetTempF);
      if (client.connected()) {
        client.publish(topic_target_pub, String(targetTempF, 1).c_str(), true);
      }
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
    client.publish(topic_state, heatOn ? "ON" : "OFF", true);
  } else {
    Serial.printf("[MQTT] Failed (rc=%d), retrying in 5s\n", client.state());
  }
}

void setup() {
  Serial.begin(115200);
  prefs.begin("furnace", false); // Namespace "furnace", read/write mode
  targetTempF = prefs.getFloat("target_f", 60.0f); // Defaults to 60.0 if unset
  Serial.printf("[NVS] Loaded target temp: %.1f F\n", targetTempF);
  pinMode(RELAY_PIN, OUTPUT);
  digitalWrite(RELAY_PIN, RELAY_ACTIVE_LOW ? HIGH : LOW); // Ensure OFF at boot
  lastSwitchTime = millis() - MIN_SWITCH_MS;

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

#if USE_WOKWI_DHT22
  float tempF = dht.readTemperature(true);
#else
  float tempC = sht31.readTemperature();
  float tempF = isnan(tempC) ? NAN : (tempC * 1.8f + 32.0f);
#endif

  // Sensor disconnect / out-of-bounds failsafe
  if (isnan(tempF) || tempF < 35.0f || tempF > 105.0f) {
    Serial.println("[FAILSAFE] Invalid sensor reading! Shutting heat OFF.");
    setRelay(false);
    delay(2000);
    return;
  }

  // Hysteresis + anti-short-cycle control
  if (millis() - lastSwitchTime >= MIN_SWITCH_MS) {
    if (!heatOn && tempF <= (targetTempF - HYSTERESIS)) {
      setRelay(true);
    } else if (heatOn && tempF >= (targetTempF + HYSTERESIS)) {
      setRelay(false);
    }
  }

  // Publish telemetry every 10 seconds
  if (millis() - lastMqttPub >= 10000) {
    lastMqttPub = millis();
    Serial.printf("Temp: %.1f F | Target: %.1f F | Heat: %s\n", tempF, targetTempF, heatOn ? "ON" : "OFF");
    if (client.connected()) {
      client.publish(topic_temp, String(tempF, 1).c_str());
    }
  }

  delay(200);
}
