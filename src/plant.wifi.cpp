// Wi-Fi + MQTT over TLS + credentials in NVS (Preferences).
// Everything network-related lives here; main.cpp only calls netSetup() / netLoop().

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <Preferences.h>
#include "plant_wifi.h"
#include "iot_display.h"
#include "iot_provision.h"

// ---------------- Network settings (not secret) ----------------
constexpr uint16_t MQTT_PORT        = 8883;
constexpr uint16_t MQTT_KEEPALIVE_S = 15;
constexpr uint32_t WIFI_RETRY_MS    = 20000;
constexpr uint32_t BACKOFF_START_MS = 1000;
constexpr uint32_t BACKOFF_MAX_MS   = 30000;

// ---------------- State ----------------
struct Credentials {
  String wifiSsid, wifiPass;
  String mqttHost;               // e.g. xxxx.emqxsl.com (no mqtts://, no port)
  String mqttUser, mqttPass;
};
static Credentials creds;

static Preferences prefs;
static constexpr const char* NVS_NAMESPACE = "plant-mon";   // max 15 chars

static WiFiClientSecure net;
PubSubClient mqtt(net);

const String TOPIC_TELEMETRY = String("iot/") + TEAM_ID + "/plant/telemetry";
const String TOPIC_STATUS    = String("iot/") + TEAM_ID + "/plant/status";
static String clientId;

static uint32_t backoffMs   = BACKOFF_START_MS;
static uint32_t lastMqttTry = 0;
static uint32_t reconnects  = 0;
uint32_t pubOk = 0, pubFail = 0;

// ============================================================================================
// Credentials in NVS
// ============================================================================================

static bool loadCredentials() {
  prefs.begin(NVS_NAMESPACE, true);
  creds.wifiSsid = prefs.getString("wifi_ssid", "");
  creds.wifiPass = prefs.getString("wifi_pass", "");
  creds.mqttHost = prefs.getString("mqtt_host", "");
  creds.mqttUser = prefs.getString("mqtt_user", "");
  creds.mqttPass = prefs.getString("mqtt_pass", "");
  prefs.end();
  return creds.wifiSsid.length() > 0 && creds.mqttHost.length() > 0 && creds.mqttUser.length() > 0;
}

static void saveCredentials() {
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

static void printCredentials() {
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
    creds.mqttHost = iotCleanHost(iotAsk("MQTT host (EMQX deployment address):"));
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

static void configureMqtt() {
  // !!! WARNING: setInsecure() = traffic is ENCRYPTED but the broker's certificate is NOT
  // !!! verified, so we cannot be sure we are talking to the real broker.
  // !!! Fine for a class project; for production use net.setCACert(<root CA>).
  net.setInsecure();
  mqtt.setServer(creds.mqttHost.c_str(), MQTT_PORT);   // keeps the pointer: don't change mqttHost later
  mqtt.setKeepAlive(MQTT_KEEPALIVE_S);
  mqtt.setSocketTimeout(5);
  mqtt.setBufferSize(512);
}

static const char* mqttStateText(int s) {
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

static bool mqttConnect() {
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

static void maintainWiFi() {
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

static void maintainMqtt() {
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
// Public functions (declared in plant_net.h)
// ============================================================================================

void netSetup() {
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
}

void netLoop() {
  maintainWiFi();
  maintainMqtt();
  mqtt.loop();                  // EVERY pass: keepalive pings + incoming packets
}

bool wifiUp() {
  return WiFi.status() == WL_CONNECTED;
}

void printNetStatus() {
  Serial.print("Team "); Serial.print(TEAM_ID); Serial.print("  client id "); Serial.println(clientId);
  printCredentials();
  Serial.print("  Wi-Fi: "); Serial.println(wifiUp() ? "connected" : "down");
  Serial.print("  MQTT : "); Serial.println(mqttStateText(mqtt.state()));
  Serial.print("  published ok/failed: "); Serial.print(pubOk); Serial.print("/"); Serial.print(pubFail);
  Serial.print("  reconnects: "); Serial.println(reconnects);
}

// A clean DISCONNECT does NOT trigger the Last Will, so publish "offline" ourselves first.
void goOfflineCleanly() {
  if (mqtt.connected()) {
    mqtt.publish(TOPIC_STATUS.c_str(), "offline", true);
    mqtt.disconnect();
  }
}