#pragma once
#include <Arduino.h>
#include <PubSubClient.h>
 
// Wi-Fi + MQTT over TLS + credentials in NVS.
// main.cpp only needs: netSetup() in setup(), netLoop() in loop(), and mqtt.publish(...).
 
#define TEAM_ID "T05"
 
extern PubSubClient mqtt;              // use mqtt.connected() / mqtt.publish(...)
extern const String TOPIC_TELEMETRY;   // iot/<TEAM_ID>/plant/telemetry
extern const String TOPIC_STATUS;      // iot/<TEAM_ID>/plant/status
extern uint32_t pubOk, pubFail;        // publish counters (shown in STATUS / OLED)
 
void netSetup();            // startup PROVISION/FORGET window, load creds, configure MQTT
void netLoop();             // call every pass of loop(): keeps Wi-Fi and MQTT connected
bool wifiUp();
void printNetStatus();      // used by the STATUS command
void goOfflineCleanly();    // publish "offline" and disconnect (before a planned reboot)
void forgetCredentials();   // FORGET command
void runProvisioning();     // PROVISION command
 