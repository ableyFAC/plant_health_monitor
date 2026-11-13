#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <Preferences.h>
#include "Adafruit_seesaw.h"
#include "Adafruit_SHT4x.h"
#include "iot_common.h"      // also pulls in iot_pins.h
#include "iot_display.h"
#include "iot_provision.h"

// Plant monitor + MQTT over TLS (HiveMQ Cloud) -> Node-RED
//
//   Soil (seesaw 0x36) + SHT40 (0x44) + photoresistor (GPIO34)
//        --> ESP32 --(Wi-Fi, TLS, MQTT, 8883)--> HiveMQ Cloud --> Node-RED dashboard
//
// Topics:
//   iot/<TEAM_ID>/plant/telemetry  JSON every PERIOD_MS, QoS 0, not retained
//   iot/<TEAM_ID>/plant/status     "online"/"offline", retained ("offline" = Last Will)
//
// Secrets are typed once in the Serial Monitor (115200, "Newline") and stored in NVS.
// Startup: PROVISION or FORGET within 3 s.  Running: HELP, STATUS, PUB, PROVISION, FORGET
//
// Libraries: Adafruit seesaw, Adafruit SHT4x, PubSubClient, Adafruit SSD1306, Adafruit GFX.
// NOTE: with Wi-Fi on, only ADC1 pins (GPIO32-39) work for analogRead. GPIO34 is fine.

// ---------------- Team / network settings (not secret) ----------------
#define TEAM_ID "T05"

constexpr uint16_t MQTT_PORT        = 8883;
constexpr uint16_t MQTT_KEEPALIVE_S = 15;
constexpr uint32_t WIFI_RETRY_MS    = 20000;
constexpr uint32_t BACKOFF_START_MS = 1000;
constexpr uint32_t BACKOFF_MAX_MS   = 30000;

// Publish period. Soil moisture, air temperature and light change over minutes,
// not seconds, so 30 s is plenty for a plant dashboard.
//   86,400,000 / 30,000 = 2,880 messages/day  (72 h = 8,640 messages)
constexpr uint32_t PERIOD_MS = 10000;
constexpr uint32_t PRINT_MS  = 5000;    // Serial printout + OLED refresh

// ---------------- Sensor settings ----------------
const uint8_t SOIL_ADDR = 0x36;
const int PHOTO_PIN     = 34;           // same pin as IoTPins::POT_ADC: don't wire the pot too
const int RAW_DRY       = 200;
const int RAW_WET       = 2000;

Adafruit_seesaw soilSensor;
bool soilSensorOk = false;
Adafruit_SHT4x sht4 = Adafruit_SHT4x();
bool shtOk = false;

// ---------------- MQTT / credentials ----------------
struct Credentials {
  String wifiSsid, wifiPass;
  String mqttHost;               // e.g. abc123.s1.eu.hivemq.cloud (no mqtts://, no port)
  String mqttUser, mqttPass;
};
Credentials creds;

Preferences prefs;
constexpr const char* NVS_NAMESPACE = "plant-mon";   // max 15 chars

WiFiClientSecure net;
PubSubClient mqtt(net);

const String TOPIC_TELEMETRY = String("iot/") + TEAM_ID + "/plant/telemetry";
const String TOPIC_STATUS    = String("iot/") + TEAM_ID + "/plant/status";
String clientId;

uint32_t backoffMs   = BACKOFF_START_MS;
uint32_t lastMqttTry = 0;
uint32_t seqNo       = 0;
uint32_t pubOk = 0, pubFail = 0, reconnects = 0;

// ============================================================================================
// Credentials in NVS
// ============================================================================================

bool loadCredentials() {
  prefs.begin(NVS_NAMESPACE, true);
  creds.wifiSsid = prefs.getString("wifi_ssid", "");
  creds.wifiPass = prefs.getString("wifi_pass", "");
  creds.mqttHost = prefs.getString("mqtt_host", "");
  creds.mqttUser = prefs.getString("mqtt_user", "");
  creds.mqttPass = prefs.getString("mqtt_pass", "");
  prefs.end();
  return creds.wifiSsid.length() > 0 && creds.mqttHost.length() > 0 && creds.mqttUser.length() > 0;
}

void saveCredentials() {
  prefs.begin(NVS_NAMESPACE, false);
  prefs.putString("wifi_ssid", creds.wifiSsid);
  prefs.putString("wifi_pass", creds.wifiPass);
  prefs.putString("mqtt_host", creds.mqttHost);
  prefs.putString("mqtt_user", creds.mqttUser);
  prefs.putString("mqtt_pass", creds.mqttPass);
  prefs.end();
}

void forgetCredentials() {
  prefs.begin(NVS_NAMESPACE, false);
  prefs.clear();
  prefs.end();
  creds = Credentials();
  Serial.println("Credentials erased from NVS.");
}

void printCredentials() {
  Serial.print("  Wi-Fi SSID    : "); Serial.println(creds.wifiSsid);
  Serial.print("  Wi-Fi password: "); Serial.println(iotMasked(creds.wifiPass));
  Serial.print("  MQTT host     : "); Serial.println(creds.mqttHost);
  Serial.print("  MQTT username : "); Serial.println(creds.mqttUser);
  Serial.print("  MQTT password : "); Serial.println(iotMasked(creds.mqttPass));
}

void runProvisioning() {
  Serial.println();
  Serial.println("=== Provisioning ===");
  Serial.println("Values are stored in this board's NVS flash, never in your source code.");
  do { creds.wifiSsid = iotAsk("Wi-Fi SSID:"); } while (creds.wifiSsid.length() == 0);
  creds.wifiPass = iotAsk("Wi-Fi password (leave empty for an open network):");
  do {
    creds.mqttHost = iotCleanHost(iotAsk("MQTT host (HiveMQ Cluster URL, e.g. abc123.s1.eu.hivemq.cloud):"));
  } while (creds.mqttHost.length() == 0);
  do { creds.mqttUser = iotAsk("MQTT username:"); } while (creds.mqttUser.length() == 0);
  creds.mqttPass = iotAsk("MQTT password:");

  saveCredentials();
  Serial.println("Saved to NVS:");
  printCredentials();
}

// ============================================================================================
// MQTT over TLS
// ============================================================================================

void configureMqtt() {
  // !!! WARNING: setInsecure() = traffic is ENCRYPTED but the broker's certificate is NOT
  // !!! verified, so we cannot be sure we are talking to the real HiveMQ server.
  // !!! Fine for a class project; for production use net.setCACert(<root CA>).
  net.setInsecure();
  mqtt.setServer(creds.mqttHost.c_str(), MQTT_PORT);   // keeps the pointer: don't change mqttHost later
  mqtt.setKeepAlive(MQTT_KEEPALIVE_S);
  mqtt.setSocketTimeout(5);
  mqtt.setBufferSize(512);
}

const char* mqttStateText(int s) {
  switch (s) {
    case MQTT_CONNECTION_TIMEOUT:      return "-4 CONNECTION_TIMEOUT (no answer: host/port/firewall?)";
    case MQTT_CONNECTION_LOST:         return "-3 CONNECTION_LOST (network dropped)";
    case MQTT_CONNECT_FAILED:          return "-2 CONNECT_FAILED (TCP/TLS failed: host name? Wi-Fi blocks 8883?)";
    case MQTT_DISCONNECTED:            return "-1 DISCONNECTED";
    case MQTT_CONNECTED:               return "0 CONNECTED";
    case MQTT_CONNECT_BAD_PROTOCOL:    return "1 BAD_PROTOCOL";
    case MQTT_CONNECT_BAD_CLIENT_ID:   return "2 BAD_CLIENT_ID";
    case MQTT_CONNECT_UNAVAILABLE:     return "3 UNAVAILABLE (broker busy)";
    case MQTT_CONNECT_BAD_CREDENTIALS: return "4 BAD_CREDENTIALS (username/password)";
    case MQTT_CONNECT_UNAUTHORIZED:    return "5 UNAUTHORIZED (credential lacks permission)";
    default:                           return "unknown";
  }
}

bool mqttConnect() {
  Serial.print("MQTT: connecting to "); Serial.print(creds.mqttHost);
  Serial.print(":"); Serial.print(MQTT_PORT); Serial.print(" as "); Serial.println(clientId);
  // Last Will: the broker publishes retained "offline" if we disappear.
  if (!mqtt.connect(clientId.c_str(), creds.mqttUser.c_str(), creds.mqttPass.c_str(),
                    TOPIC_STATUS.c_str(), 1, true, "offline")) {
    return false;
  }
  mqtt.publish(TOPIC_STATUS.c_str(), "online", true);
  return true;
}

void maintainWiFi() {
  static uint32_t lastBegin = 0;
  static bool started = false, wasUp = false;
  const bool up = (WiFi.status() == WL_CONNECTED);
  if (up && !wasUp) { Serial.print("Wi-Fi: connected, IP "); Serial.println(WiFi.localIP()); }
  if (!up && wasUp) Serial.println("Wi-Fi: connection lost");
  wasUp = up;
  if (!up && (!started || millis() - lastBegin >= WIFI_RETRY_MS)) {
    started = true;
    lastBegin = millis();
    Serial.print("Wi-Fi: connecting to "); Serial.println(creds.wifiSsid);
    WiFi.begin(creds.wifiSsid.c_str(), creds.wifiPass.c_str());
  }
}

void maintainMqtt() {
  if (WiFi.status() != WL_CONNECTED || mqtt.connected()) return;
  if (millis() - lastMqttTry < backoffMs) return;     // non-blocking backoff
  lastMqttTry = millis();
  if (mqttConnect()) {
    Serial.println("MQTT: connected");
    backoffMs = BACKOFF_START_MS;
    reconnects++;
  } else {
    Serial.print("MQTT: failed, "); Serial.println(mqttStateText(mqtt.state()));
    backoffMs = min(backoffMs * 2, BACKOFF_MAX_MS) + (millis() % 500);
  }
}

// ============================================================================================
// Sensors
// ============================================================================================

struct Reading {
  bool soilOk = false, airOk = false;
  uint16_t soilRaw = 0;
  float soilPct = 0, soilTempC = 0;
  float airTempC = 0, humidity = 0;
  int lightRaw = 0;
  float lightPct = 0;
};

float rawToPercent(uint16_t raw) {
  float pct = (float)((int)raw - RAW_DRY) / (RAW_WET - RAW_DRY) * 100.0f;
  return constrain(pct, 0.0f, 100.0f);
}

float lightToPercent(int raw) {
  return (raw / 4095.0f) * 100.0f;
}

Reading readSensors() {
  Reading r;
  if (soilSensorOk) {
    r.soilRaw   = soilSensor.touchRead(0);
    r.soilPct   = rawToPercent(r.soilRaw);
    r.soilTempC = soilSensor.getTemp();
    r.soilOk    = true;
  }
  if (shtOk) {
    sensors_event_t hum, temp;
    if (sht4.getEvent(&hum, &temp)) {
      r.airTempC = temp.temperature;
      r.humidity = hum.relative_humidity;
      r.airOk    = true;
    }
  }
  r.lightRaw = analogRead(PHOTO_PIN);
  r.lightPct = lightToPercent(r.lightRaw);
  return r;
}

void printReading(const Reading& r) {
  if (r.soilOk) Serial.printf("Soil Moisture: %u raw (%.0f%%) | Soil Temp: %.1f C\n",
                              r.soilRaw, r.soilPct, r.soilTempC);
  if (r.airOk)  Serial.printf("Air Temp: %.1f C | Humidity: %.1f%% RH\n", r.airTempC, r.humidity);
  else if (shtOk) Serial.println("SHT40 read failed.");
  Serial.printf("Light: %d raw | Brightness: %.1f%%\n", r.lightRaw, r.lightPct);
  Serial.println("---------------------------");
}

// 128x64 OLED, size-1 text: ~21 characters per line.
void drawReading(const Reading& r) {
  const bool w = (WiFi.status() == WL_CONNECTED);
  String line1 = r.soilOk ? "Soil " + String(r.soilPct, 0) + "%  " + String(r.soilTempC, 1) + "C"
                          : String("Soil: no sensor");
  String line2 = r.airOk  ? "Air " + String(r.airTempC, 1) + "C  " + String(r.humidity, 0) + "%RH"
                          : String("Air: no SHT40");
  String line3 = "Light " + String(r.lightPct, 0) + "%";
  String line4 = String(w ? "WiFi " : "WiFi down ") + (mqtt.connected() ? "MQTT ok" : "MQTT ...")
               + " " + String((unsigned long)pubOk);
  iotDisplayLines(line1, line2, line3, line4);
}

// Format a float, or JSON null if the sensor is missing.
void fmt(char* out, size_t n, bool ok, float v, const char* f = "%.2f") {
  if (ok) snprintf(out, n, f, v); else snprintf(out, n, "null");
}

bool publishTelemetry() {
  if (!mqtt.connected()) return false;
  Reading r = readSensors();

  char soilRaw[12], soilPct[12], soilT[12], airT[12], hum[12];
  if (r.soilOk) snprintf(soilRaw, sizeof soilRaw, "%u", r.soilRaw); else strcpy(soilRaw, "null");
  fmt(soilPct, sizeof soilPct, r.soilOk, r.soilPct, "%.1f");
  fmt(soilT,   sizeof soilT,   r.soilOk, r.soilTempC);
  fmt(airT,    sizeof airT,    r.airOk,  r.airTempC);
  fmt(hum,     sizeof hum,     r.airOk,  r.humidity);

  char buf[320];
  int n = snprintf(buf, sizeof buf,
    "{\"seq\":%lu,\"soil_raw\":%s,\"soil_pct\":%s,\"soil_temp_c\":%s,"
    "\"air_temp_c\":%s,\"humidity_pct\":%s,\"light_raw\":%d,\"light_pct\":%.1f,"
    "\"rssi\":%d,\"uptime_s\":%lu}",
    (unsigned long)++seqNo, soilRaw, soilPct, soilT, airT, hum,
    r.lightRaw, r.lightPct, (int)WiFi.RSSI(), (unsigned long)(millis() / 1000));
  if (n < 0 || n >= (int)sizeof buf) return false;

  Serial.print("PUB "); Serial.print(TOPIC_TELEMETRY); Serial.print(" "); Serial.println(buf);
  return mqtt.publish(TOPIC_TELEMETRY.c_str(), buf, false);
}

// ============================================================================================
// Serial console
// ============================================================================================

void printHelp() {
  Serial.println("Commands: HELP | STATUS | PUB (publish now) | PROVISION | FORGET");
}

void printStatus() {
  Serial.print("Team "); Serial.print(TEAM_ID); Serial.print("  client id "); Serial.println(clientId);
  printCredentials();
  Serial.print("  Wi-Fi: "); Serial.println(WiFi.status() == WL_CONNECTED ? "connected" : "down");
  Serial.print("  MQTT : "); Serial.println(mqttStateText(mqtt.state()));
  Serial.print("  published ok/failed: "); Serial.print(pubOk); Serial.print("/"); Serial.print(pubFail);
  Serial.print("  reconnects: "); Serial.println(reconnects);
  Serial.print("  period: "); Serial.print(PERIOD_MS); Serial.println(" ms");
}

// A clean DISCONNECT does NOT trigger the Last Will, so publish "offline" ourselves first.
void goOfflineCleanly() {
  if (mqtt.connected()) {
    mqtt.publish(TOPIC_STATUS.c_str(), "offline", true);
    mqtt.disconnect();
  }
}

void handleCommand(String line) {
  line.trim();
  line.toUpperCase();
  if (line.length() == 0) return;
  if (line == "HELP")   { printHelp(); return; }
  if (line == "STATUS") { printStatus(); return; }
  if (line == "PUB") {
    if (!mqtt.connected()) { Serial.println("ERR not connected to the broker"); return; }
    if (publishTelemetry()) pubOk++; else pubFail++;
    return;
  }
  if (line == "FORGET")    { goOfflineCleanly(); forgetCredentials(); Serial.println("Rebooting..."); ESP.restart(); return; }
  if (line == "PROVISION") { goOfflineCleanly(); runProvisioning();   Serial.println("Rebooting..."); ESP.restart(); return; }
  Serial.println("ERR unknown command. Type HELP");
}

void pollConsole() {
  static String buf;
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\r') continue;
    if (c == '\n') { handleCommand(buf); buf = ""; continue; }
    if (buf.length() < 60) buf += c;
  }
}

// ============================================================================================

void setup() {
  iotStartSerial("Plant Monitor + MQTT");
  iotInitI2C();                 // SDA 21, SCL 22
  iotInitSPI();                 // for the OLED
  iotInitDisplay();
  analogReadResolution(12);     // 0-4095
  pinMode(PHOTO_PIN, INPUT);

  // Soil sensor
  soilSensorOk = soilSensor.begin(SOIL_ADDR);
  if (soilSensorOk) { Serial.print("Soil sensor found, seesaw version: "); Serial.println(soilSensor.getVersion(), HEX); }
  else Serial.println("Soil sensor NOT found. Check wiring and address.");

  // SHT40
  shtOk = sht4.begin(&Wire);
  if (shtOk) {
    Serial.print("SHT40 found, serial number: 0x"); Serial.println(sht4.readSerial(), HEX);
    sht4.setPrecision(SHT4X_HIGH_PRECISION);
    sht4.setHeater(SHT4X_NO_HEATER);
  } else Serial.println("SHT40 NOT found. Check wiring (address 0x44).");

  // Unique client id
  uint64_t chip = ESP.getEfuseMac();
  char idbuf[40];
  snprintf(idbuf, sizeof idbuf, "plant-%s-%08lX", TEAM_ID, (unsigned long)(chip & 0xFFFFFFFF));
  clientId = idbuf;

  // Startup window: 3 s to type PROVISION or FORGET.
  Serial.println("Type PROVISION (new credentials) or FORGET (erase) within 3 s...");
  iotDisplayLines("Plant monitor", "PROVISION/FORGET?", "(3 s, Serial)");
  String cmd = iotReadLine(3000);
  cmd.toUpperCase();
  if (cmd == "FORGET") forgetCredentials();

  bool haveCreds = loadCredentials();
  if (cmd == "PROVISION" || !haveCreds) {
    if (!haveCreds) Serial.println("No credentials in NVS yet.");
    iotDisplayLines("Plant monitor", "Provisioning:", "use Serial Monitor");
    runProvisioning();
  } else {
    Serial.println("Credentials loaded from NVS:");
    printCredentials();
  }

  WiFi.mode(WIFI_STA);
  configureMqtt();
  printHelp();
}

void loop() {
  pollConsole();
  maintainWiFi();
  maintainMqtt();
  mqtt.loop();                  // EVERY pass: keepalive pings + incoming packets

  static uint32_t lastPrint = 0;
  if (iotEvery(PRINT_MS, lastPrint)) {
    Reading r = readSensors();
    printReading(r);
    drawReading(r);
  }

  static uint32_t lastPub = 0;
  if (iotEvery(PERIOD_MS, lastPub)) {
    if (mqtt.connected()) { if (publishTelemetry()) pubOk++; else pubFail++; }
  }
}