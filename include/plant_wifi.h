#pragma once
#include <Arduino.h>
#include <PubSubClient.h>
 
// Wi-Fi + MQTT over TLS + credentials in NVS.
// main.cpp only needs: netSetup() in setup(), netLoop() in loop(), and mqtt.publish(...).
 
#define TEAM_ID "T05"
#define DEVICE_ID "plant-05"           // the "device_id" in every message and part of the topics
 
extern PubSubClient mqtt;              // use mqtt.connected() / mqtt.publish(...)
extern const String TOPIC_TELEMETRY;   // plant/<DEVICE_ID>/telemetry  JSON reading, not retained
extern const String TOPIC_ALERT;       // plant/<DEVICE_ID>/alert      JSON, when a limit is crossed
extern const String TOPIC_STATUS;      // plant/<DEVICE_ID>/status     "online"/"offline", retained
extern uint32_t pubOk, pubFail;        // publish counters (shown in STATUS / OLED)
 
void netSetup();            // startup PROVISION/WIFI/FORGET window, load creds, configure MQTT
void netLoop();             // call every pass of loop(): keeps Wi-Fi and MQTT connected
bool wifiUp();
void printNetStatus();      // used by the STATUS command
void goOfflineCleanly();    // publish "offline" and disconnect (before a planned reboot)
void forgetCredentials();   // FORGET command, after the user answered YES
void runProvisioning();     // PROVISION command
bool runWifiProvisioning(); // WIFI command: new SSID/password only, MQTT settings kept
 
// Facts the telemetry needs so every gap in the 72-hour log can be explained afterwards.
uint32_t netEpoch();          // Unix time from NTP, 0 until the clock has been set
uint32_t netBootCount();      // how many times this board has started (kept in NVS)
const char* netResetReason(); // why it last restarted: "poweron", "task_wdt", "brownout", ...
uint32_t netMqttConnects();   // successful broker connections since this boot
