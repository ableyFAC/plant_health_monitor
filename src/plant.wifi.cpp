// Wi-Fi + MQTT over TLS + credentials in NVS (Preferences).
// Everything network-related lives here; main.cpp only calls netSetup() / netLoop().

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <Preferences.h>
#include <esp_system.h>
#include <time.h>
#include "plant_wifi.h"
#include "broker_ca.h"           // BROKER_ROOT_CA_PEM: the root CA the broker's certificate must chain to
#include "iot_display.h"
#include "iot_provision.h"

// ---------------- Network settings (not secret) ----------------
constexpr uint16_t MQTT_PORT        = 8883;
constexpr uint16_t MQTT_KEEPALIVE_S = 15;
constexpr uint32_t WIFI_RETRY_MS    = 20000;
constexpr uint32_t BACKOFF_START_MS = 1000;
constexpr uint32_t BACKOFF_MAX_MS   = 30000;
// mqtt.connect() blocks loop() while it resolves the host name, opens the TCP socket, does the
// TLS handshake and waits for the broker's answer. Worst case is about 50 s: DNS up to ~14 s
// (fixed in the core), TCP 10 s, TLS 20 s, CONNACK 5 s (setSocketTimeout). That has to stay
// under the watchdog timeout in main.cpp (90 s); the TLS default alone would be 120 s.
constexpr uint32_t TCP_CONNECT_TIMEOUT_S   = 10;
constexpr uint32_t TLS_HANDSHAKE_TIMEOUT_S = 20;
// The telemetry buffer in main.cpp is 480 bytes; add the topic and the MQTT header.
constexpr uint16_t MQTT_BUFFER_BYTES = 768;
// Any time after this (Nov 2023) means NTP has set the clock; before it, the clock is unset.
constexpr time_t   CLOCK_VALID_AFTER = 1700000000;

// ---------------- State ----------------
struct Credentials {
  String wifiSsid, wifiPass;
  String mqttHost;               // e.g. xxxx.emqxsl.com (no mqtts://, no port)
  String mqttUser, mqttPass;
};
static Credentials creds;

static Preferences prefs;
static constexpr const char* NVS_NAMESPACE = "plant-mon";   // max 15 chars
// The boot counter has its own namespace so FORGET (which clears plant-mon) does not reset it.
static constexpr const char* NVS_STATS_NAMESPACE = "plant-stat";

static WiFiClientSecure net;
PubSubClient mqtt(net);

const String TOPIC_TELEMETRY = String("plant/") + DEVICE_ID + "/telemetry";
const String TOPIC_ALERT     = String("plant/") + DEVICE_ID + "/alert";
const String TOPIC_STATUS    = String("plant/") + DEVICE_ID + "/status";
static String clientId;

static uint32_t backoffMs   = BACKOFF_START_MS;
static uint32_t lastMqttTry = 0;
static uint32_t reconnects  = 0;     // successful broker connections since boot (the first one counts)
static uint32_t wifiDrops   = 0;     // times the Wi-Fi link was lost since boot
static uint32_t bootCount   = 0;     // from NVS, +1 on every start
uint32_t pubOk = 0, pubFail = 0;

// ============================================================================================
// Boot counter, reset reason, clock
// ============================================================================================

// seq restarts at 1 after every reboot, so the log needs something that tells boots apart.
static void loadBootCount() {
  prefs.begin(NVS_STATS_NAMESPACE, false);
  bootCount = prefs.getUInt("boots", 0) + 1;
  prefs.putUInt("boots", bootCount);
  prefs.end();
}

uint32_t netBootCount() { return bootCount; }

const char* netResetReason() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:   return "poweron";     // power applied, or the EN button
    case ESP_RST_EXT:       return "external";
    case ESP_RST_SW:        return "software";    // ESP.restart(): PROVISION / WIFI / FORGET
    case ESP_RST_PANIC:     return "panic";       // crash (exception)
    case ESP_RST_INT_WDT:   return "int_wdt";
    case ESP_RST_TASK_WDT:  return "task_wdt";    // loop() hung and our watchdog fired
    case ESP_RST_WDT:       return "wdt";
    case ESP_RST_DEEPSLEEP: return "deepsleep";
    case ESP_RST_BROWNOUT:  return "brownout";    // supply voltage dipped
    case ESP_RST_SDIO:      return "sdio";
    default:                return "unknown";
  }
}

uint32_t netEpoch() {
  const time_t now = time(nullptr);
  return now > CLOCK_VALID_AFTER ? (uint32_t)now : 0;
}

uint32_t netMqttConnects() { return reconnects; }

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

// True if the text has bytes below 0x20 or DEL: what arrow keys and backspace send.
static bool hasControlChars(const String& text) {
  for (size_t i = 0; i < text.length(); i++) {
    const uint8_t c = (uint8_t)text[i];
    if (c < 0x20 || c == 0x7F) return true;
  }
  return false;
}

// Change only the Wi-Fi network. The MQTT host/username/password stay as they are, so the
// board can be moved to another network by someone who does not know the broker password.
// An empty SSID cancels and keeps the old values. Returns true if something was saved.
bool runWifiProvisioning() {
  loadCredentials();
  Serial.println();
  Serial.println("=== Wi-Fi only ===");
  String ssid = iotAsk("New Wi-Fi SSID (empty = cancel):");
  if (ssid.length() == 0) {
    Serial.println("Cancelled, nothing changed.");
    return false;
  }
  String pass = iotAsk("Wi-Fi password (leave empty for an open network):");
  // A serial monitor does not edit the line: arrow keys and backspace are sent to the board as
  // bytes and would be stored as part of the name. Refuse them instead of saving a broken name.
  if (hasControlChars(ssid) || hasControlChars(pass) || ssid.length() > 32 || pass.length() > 63) {
    Serial.println("Not saved: the text contains arrow-key or backspace codes, or is too long");
    Serial.println("(name max 32, password max 63). Type WIFI again and type each value in one go.");
    Serial.println("If you make a typo, press Enter and start over; do not use backspace or arrows.");
    return false;
  }
  creds.wifiSsid = ssid;
  creds.wifiPass = pass;
  saveCredentials();
  // Show only what was just typed. The MQTT host and username stay hidden: WIFI needs no login.
  Serial.println("Saved to NVS:");
  Serial.print("  Wi-Fi SSID    : "); Serial.println(creds.wifiSsid);
  Serial.print("  Wi-Fi password: "); Serial.println(iotMasked(creds.wifiPass));
  return true;
}

// ============================================================================================
// MQTT over TLS
// ============================================================================================

static void configureMqtt() {
  // Verify the broker. The TLS handshake only succeeds if the broker's certificate chains to
  // this root CA and was issued for the host name we connect to. Without this line the link is
  // still encrypted, but anyone who can answer in the broker's place (fake access point, DNS
  // spoofing) gets our MQTT username and password. With a wrong or fake certificate the
  // connection now fails with state -2 instead.
  net.setCACert(BROKER_ROOT_CA_PEM);
  net.setTimeout(TCP_CONNECT_TIMEOUT_S);                // seconds (WiFiClientSecure, not Stream)
  net.setHandshakeTimeout(TLS_HANDSHAKE_TIMEOUT_S);     // default is 120 s, longer than the watchdog
  mqtt.setServer(creds.mqttHost.c_str(), MQTT_PORT);   // keeps the pointer: don't change mqttHost later
  mqtt.setKeepAlive(MQTT_KEEPALIVE_S);
  mqtt.setSocketTimeout(5);
  mqtt.setBufferSize(MQTT_BUFFER_BYTES);
}

static const char* mqttStateText(int s) {
  switch (s) {
    case MQTT_CONNECTION_TIMEOUT:      return "-4 CONNECTION_TIMEOUT (no answer: host/port/firewall?)";
    case MQTT_CONNECTION_LOST:         return "-3 CONNECTION_LOST (network dropped)";
    case MQTT_CONNECT_FAILED:          return "-2 CONNECT_FAILED (TCP/TLS failed: host name? Wi-Fi blocks 8883? broker certificate not accepted?)";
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
  // The host name and client id are not printed: anyone can read this console over USB.
  Serial.print("MQTT: connecting to the broker on port "); Serial.println(MQTT_PORT);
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
  if (up && !wasUp) {
    Serial.print("Wi-Fi: connected, IP "); Serial.println(WiFi.localIP());
    // Start (or restart) NTP. UTC, no daylight saving: "ts" in the messages is Unix time.
    configTime(0, 0, "pool.ntp.org", "time.nist.gov");
  }
  if (!up && wasUp) { Serial.println("Wi-Fi: connection lost"); wifiDrops++; }
  wasUp = up;
  if (!up && (!started || millis() - lastBegin >= WIFI_RETRY_MS)) {
    started = true;
    lastBegin = millis();
    Serial.println("Wi-Fi: connecting...");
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
// Public functions (declared in plant_wifi.h)
// ============================================================================================

void netSetup() {
  loadBootCount();
  Serial.print("Boot #"); Serial.print(bootCount);
  Serial.print(", reset reason: "); Serial.println(netResetReason());

  // Unique client id
  uint64_t chip = ESP.getEfuseMac();
  char idbuf[40];
  snprintf(idbuf, sizeof idbuf, "plant-%s-%08lX", TEAM_ID, (unsigned long)(chip & 0xFFFFFFFF));
  clientId = idbuf;

  // Startup window: 3 s to type PROVISION, WIFI or FORGET.
  Serial.println("Type PROVISION (new credentials), WIFI (Wi-Fi only) or FORGET (erase) within 3 s...");
  iotDisplayLines("Plant monitor", "PROVISION/WIFI/", "FORGET? (3 s, Serial)");
  String cmd = iotReadLine(3000);
  cmd.toUpperCase();
  if (cmd == "FORGET") {
    // Same question as the FORGET command while running: one word must not be enough to erase.
    // Waiting here is fine, the watchdog is only started after netSetup().
    Serial.println("This erases the stored Wi-Fi and MQTT settings.");
    Serial.println("Type YES to erase, or NO to cancel. No answer in 30 s also cancels.");
    String answer = iotReadLine(30000);
    answer.toUpperCase();
    if (answer == "YES" || answer == "FORGET YES") forgetCredentials();
    else Serial.println("Cancelled, nothing was erased.");
  }
  if (cmd == "WIFI") runWifiProvisioning();

  bool haveCreds = loadCredentials();
  if (cmd == "PROVISION" || !haveCreds) {
    if (!haveCreds) Serial.println("No credentials in NVS yet.");
    iotDisplayLines("Plant monitor", "Provisioning:", "use Serial Monitor");
    runProvisioning();
  } else {
    // Only say that they are there. The Wi-Fi name, broker host and username are not printed,
    // because this text appears every time someone opens the serial monitor.
    Serial.println("Credentials loaded from NVS.");
  }

  // Keep the Wi-Fi driver from saving its own copy of the SSID and password in flash
  // (namespace nvs.net80211). This only stops new copies: one saved by older firmware stays
  // there until the NVS partition is erased from the laptop (see the README).
  WiFi.persistent(false);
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
  // No Wi-Fi name, broker host, username or client id here: STATUS needs no login.
  Serial.print("Team "); Serial.println(TEAM_ID);
  Serial.print("  Wi-Fi: "); Serial.println(wifiUp() ? "connected" : "down");
  Serial.print("  MQTT : "); Serial.println(mqttStateText(mqtt.state()));
  Serial.print("  published ok/failed: "); Serial.print(pubOk); Serial.print("/"); Serial.print(pubFail);
  Serial.print("  broker connects: "); Serial.print(reconnects);
  Serial.print("  Wi-Fi drops: "); Serial.println(wifiDrops);
  Serial.print("  boot #"); Serial.print(bootCount);
  Serial.print("  last reset: "); Serial.print(netResetReason());
  Serial.print("  clock (Unix): ");
  if (netEpoch()) Serial.println(netEpoch()); else Serial.println("not set yet");
}

// A clean DISCONNECT does NOT trigger the Last Will, so publish "offline" ourselves first.
void goOfflineCleanly() {
  if (mqtt.connected()) {
    mqtt.publish(TOPIC_STATUS.c_str(), "offline", true);
    mqtt.disconnect();
  }
}