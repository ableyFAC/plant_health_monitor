#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>                // only for WiFi.RSSI() in the telemetry JSON
#include <esp_task_wdt.h>
#include "Adafruit_seesaw.h"
#include "Adafruit_SHT4x.h"
#include "iot_common.h"          // also pulls in iot_pins.h
#include "iot_display.h"
#include "plant_wifi.h"           // Wi-Fi + MQTT + credentials (plant.wifi.cpp)
#include "plant_logic.h"         // conversions, alert limits, JSON, offline queue (lib/plant_logic)

// Plant monitor + MQTT over TLS (EMQX Cloud) -> Node-RED
//
//   Soil (seesaw 0x36) + SHT40 (0x44) + photoresistor (GPIO34)
//        --> ESP32 --(Wi-Fi, TLS, MQTT, 8883)--> EMQX Cloud --> Node-RED dashboard
//
// Topics:
//   plant/<DEVICE_ID>/telemetry  JSON reading every period, QoS 0, not retained
//   plant/<DEVICE_ID>/alert      JSON, sent right away when a reading crosses a limit
//   plant/<DEVICE_ID>/status     "online"/"offline", retained ("offline" = Last Will)
//
// Secrets are typed once in the Serial Monitor (115200, "Newline") and stored in NVS.
// Startup: PROVISION, WIFI or FORGET within 3 s.
// Running: HELP, STATUS, PUB, FAST, WIFI, PROVISION, FORGET (asks YES or NO before erasing)
//
// Libraries: Adafruit seesaw, Adafruit SHT4x, PubSubClient, Adafruit SSD1306, Adafruit GFX.
// NOTE: with Wi-Fi on, only ADC1 pins (GPIO32-39) work for analogRead. GPIO34 is fine.

// Publish period.
//   Normal: one reading every 15 minutes, as in the Progress Report. Soil moisture, room
//   temperature and daylight change over hours, so 15 minutes loses nothing a person would act on.
//     86,400,000 / 900,000 = 96 messages/day  (72 h = 288 messages)
//   The period does not decide how fast "offline" is noticed: that is the 15 s MQTT keepalive.
//   Fast: 10 s, switched on with the FAST command, so a demo shows the dashboard moving.
//   Alerts do not wait for the period: the limits are checked on every 5 s reading.
constexpr uint32_t PERIOD_NORMAL_MS = 15UL * 60UL * 1000UL;
constexpr uint32_t PERIOD_FAST_MS   = 10000;
constexpr uint32_t CHECK_MS         = 5000;    // sensor read + alert check + OLED
// The readings are printed less often than they are checked, so the serial monitor stays
// readable while someone types a command. An alert that changes is still printed at once.
constexpr uint32_t PRINT_MS         = 15000;

// Sending what is waiting in the queue: one message per pass, a short pause between messages so
// a long backlog does not block loop(), and a longer pause after a failed publish.
constexpr uint32_t DRAIN_GAP_MS   = 250;
constexpr uint32_t DRAIN_RETRY_MS = 2000;

// If loop() stops running for this long the watchdog reboots the board. It has to be longer
// than the worst blocking call, which is mqtt.connect() (about 50 s, see plant.wifi.cpp).
constexpr uint32_t WDT_TIMEOUT_S = 90;

// A sensor that did not answer at boot is tried again this often.
constexpr uint32_t SENSOR_RETRY_MS = 60000;

// ---------------- Sensor settings ----------------
const uint8_t SOIL_ADDR = 0x36;
const int PHOTO_PIN = 34;           // same pin as IoTPins::POT_ADC: don't wire the pot too
const uint16_t SOIL_READ_FAILED = 65535;   // what the seesaw library returns when I2C fails

// ---------------- Local alert outputs ----------------
const uint8_t LED_PIN    = IoTPins::LED_1;    // red LED (GPIO2, also the blue LED on the board)
const uint8_t BUZZER_PIN = IoTPins::BUZZER;   // passive buzzer (GPIO27)

// Alert limits. The numbers are the team's house-plant limits and live in
// lib/plant_logic/plant_logic.h (struct Thresholds); sources are in the README.
const plant::Thresholds LIMITS;

Adafruit_seesaw soilSensor;
bool soilSensorOk = false;
Adafruit_SHT4x sht4 = Adafruit_SHT4x();
bool shtOk = false;

using plant::Reading;

uint32_t seqNo = 0;                 // reading counter since boot: a missing seq = a lost message
uint32_t periodMs = PERIOD_NORMAL_MS;
uint32_t lastCaptureMs = 0;
bool firstCaptureDone = false;

Reading latest;                     // most recent reading (for the OLED and the alert messages)
uint8_t alertMask = 0;              // alerts that are active right now
uint8_t reportedMask = 0;           // alert states the broker has been told about
plant::RecordQueue queue;           // readings waiting to be published

// ============================================================================================
// Sensorsr
// ============================================================================================

// Returns true if the sensor answered. Used at boot and again later if it was missing then.
bool beginSoilSensor()
{
  soilSensorOk = soilSensor.begin(SOIL_ADDR);
  if (soilSensorOk) { Serial.print("Soil sensor found, seesaw version: "); Serial.println(soilSensor.getVersion(), HEX); }
  return soilSensorOk;
}

bool beginAirSensor()
{
  shtOk = sht4.begin(&Wire);
  if (shtOk)
  {
    Serial.print("SHT40 found, serial number: 0x"); Serial.println(sht4.readSerial(), HEX);
    sht4.setPrecision(SHT4X_HIGH_PRECISION);
    sht4.setHeater(SHT4X_NO_HEATER);
  }
  return shtOk;
}

// If a sensor did not answer at boot (loose wire, or a reboot at a bad moment), keep trying so
// it does not stay missing until someone presses reset.
void retryMissingSensors()
{
  if (soilSensorOk && shtOk) return;
  static uint32_t lastTry = 0;
  if (!iotEvery(SENSOR_RETRY_MS, lastTry)) return;
  if (!soilSensorOk) beginSoilSensor();
  if (!shtOk) beginAirSensor();
}

Reading readSensors() 
{
  Reading r;
  if (soilSensorOk) 
  {
    r.soilRaw = soilSensor.touchRead(0);
    if (r.soilRaw != SOIL_READ_FAILED)
    {
      r.soilPct   = plant::soilRawToPercent(r.soilRaw);
      r.soilTempC = soilSensor.getTemp();
      r.soilOk    = true;
    }
  }
  if (shtOk) 
  {
    sensors_event_t hum, temp;
    if (sht4.getEvent(&hum, &temp)) 
    {
      r.airTempC = temp.temperature;
      r.humidity = hum.relative_humidity;
      r.airOk    = true;
    }
  }
  r.lightRaw = analogRead(PHOTO_PIN);
  r.lightPct = plant::lightRawToPercent(r.lightRaw);
  r.lightFc  = plant::lightRawToFootCandles(r.lightRaw);
  return r;
}

// ============================================================================================
// Alerts: decide, act locally, tell the broker
// ============================================================================================

// Compare the reading with the limits. On a change: print it, and for dry soil light the red LED
// and beep once. Publishing is done separately so it also works after an outage.
void updateAlerts(const Reading& r)
{
  const uint8_t now = plant::evaluateAlerts(r, LIMITS, alertMask);
  const uint8_t changed = now ^ alertMask;
  for (uint8_t bit = 0; bit < plant::ALERT_COUNT; bit++)
  {
    const uint8_t m = plant::alertBitMask(bit);
    if (!(changed & m)) continue;
    const bool raised = (now & m) != 0;
    Serial.printf("ALERT %s %s: value %.1f, limit %.1f\n", plant::alertName(bit),
                  raised ? "raised" : "cleared",
                  plant::alertValue(bit, r), plant::alertThreshold(bit, LIMITS));
    if (raised && bit == plant::ALERT_SOIL_DRY)
    {
      tone(BUZZER_PIN, 2000, 200);       // one short beep, does not block
    }
  }
  digitalWrite(LED_PIN, (now & plant::alertBitMask(plant::ALERT_SOIL_DRY)) ? HIGH : LOW);
  alertMask = now;
}

// Publish every alert whose state differs from what the broker last heard. Because it compares
// states instead of reacting to the moment of the change, an alert raised while the device was
// offline is still sent once the connection is back.
void publishPendingAlerts()
{
  if (!mqtt.connected()) return;
  const uint8_t diff = alertMask ^ reportedMask;
  if (diff == 0) return;

  static uint32_t lastTry = 0;
  if (millis() - lastTry < DRAIN_GAP_MS) return;
  lastTry = millis();

  for (uint8_t bit = 0; bit < plant::ALERT_COUNT; bit++)
  {
    const uint8_t m = plant::alertBitMask(bit);
    if (!(diff & m)) continue;
    const bool active = (alertMask & m) != 0;
    char buf[200];
    const int n = plant::formatAlert(buf, sizeof buf, DEVICE_ID, plant::alertName(bit), active,
                                     plant::alertValue(bit, latest),
                                     plant::alertThreshold(bit, LIMITS), netEpoch());
    if (n > 0 && mqtt.publish(TOPIC_ALERT.c_str(), buf, false))
    {
      reportedMask ^= m;
      Serial.print("PUB "); Serial.print(TOPIC_ALERT); Serial.print(" "); Serial.println(buf);
    }
    return;                              // one alert per pass keeps loop() quick
  }
}

// ============================================================================================
// Telemetry: every reading goes into the queue, the queue is sent when the broker is reachable
// ============================================================================================

void captureRecord()
{
  latest = readSensors();
  updateAlerts(latest);

  plant::Record rec;
  rec.seq       = ++seqNo;
  rec.ts        = netEpoch();                    // 0 if NTP has not answered yet
  rec.uptimeS   = millis() / 1000;
  rec.soilRaw   = latest.soilRaw;
  rec.lightRaw  = (uint16_t)latest.lightRaw;
  rec.soilTempC = latest.soilTempC;
  rec.airTempC  = latest.airTempC;
  rec.humidity  = latest.humidity;
  rec.rssi      = wifiUp() ? (int8_t)constrain(WiFi.RSSI(), -128, 0) : 0;
  rec.alerts    = alertMask;
  rec.soilOk    = latest.soilOk;
  rec.airOk     = latest.airOk;

  if (!queue.push(rec))
  {
    Serial.println("Queue full: the oldest unsent reading was dropped.");
  }
  if (!mqtt.connected())
  {
    Serial.printf("Offline: reading seq %lu queued (%u waiting).\n",
                  (unsigned long)rec.seq, (unsigned)queue.size());
  }
}

// Send the oldest waiting reading. It is only removed from the queue after publish() succeeds.
void drainQueue()
{
  if (!mqtt.connected() || queue.empty()) return;

  static uint32_t lastTry = 0;
  static uint32_t waitMs = 0;
  if (millis() - lastTry < waitMs) return;
  lastTry = millis();

  plant::Record rec;
  queue.peek(rec);

  plant::TelemetryMeta meta;
  meta.deviceId     = DEVICE_ID;
  meta.resetReason  = netResetReason();
  meta.boot         = netBootCount();
  meta.periodS      = periodMs / 1000;
  meta.nowTs        = netEpoch();
  meta.nowUptimeS   = millis() / 1000;
  meta.mqttConnects = netMqttConnects();
  meta.dropped      = queue.dropped();

  char buf[480];
  const int n = plant::formatTelemetry(buf, sizeof buf, rec, meta);
  if (n < 0)
  {
    // Cannot happen (the unit tests check the worst case fits), but never get stuck on one record.
    Serial.println("ERR telemetry did not fit in the buffer, reading skipped.");
    queue.pop();
    pubFail++;
    return;
  }

  if (mqtt.publish(TOPIC_TELEMETRY.c_str(), buf, false))
  {
    queue.pop();
    pubOk++;
    waitMs = DRAIN_GAP_MS;
    Serial.print("PUB "); Serial.print(TOPIC_TELEMETRY); Serial.print(" "); Serial.println(buf);
  }
  else
  {
    pubFail++;
    waitMs = DRAIN_RETRY_MS;
    Serial.println("PUB failed, will retry.");
  }
}

// ============================================================================================
// Serial + OLED output
// ============================================================================================

void printReading(const Reading& r) 
{
  if (r.soilOk) 
  {
    Serial.printf("Soil Moisture: %u raw (%.0f%%) | Soil Temp: %.1f C\n",
                  r.soilRaw, r.soilPct, r.soilTempC);
  }
  else if (soilSensorOk)
  {
    Serial.println("Soil sensor read failed.");
  }
  if (r.airOk) 
  {
    Serial.printf("Air Temp: %.1f C (%.1f F) | Humidity: %.1f%% RH\n",
                  r.airTempC, plant::cToF(r.airTempC), r.humidity);
  } 
  else if (shtOk) 
  {
    Serial.println("SHT40 read failed.");
  }
  Serial.printf("Light: %d raw | Brightness: %.1f%% | in foot candles: %.1f\n",
                r.lightRaw, r.lightPct, r.lightFc);

  char alerts[120];
  plant::formatAlertList(alerts, sizeof alerts, alertMask);
  Serial.printf("Status: %s | active alerts: %s\n", plant::statusText(alertMask), alerts);
  Serial.println("---------------------------");
}

// 128x64 OLED, size-1 text: ~21 characters per line, 8 lines. We use 7.
void drawReading(const Reading& r) 
{
  String line1 = r.soilOk ? "Soil " + String(r.soilPct, 0) + "%  " + String(r.soilTempC, 1) + "C"
                          : String("Soil: no sensor");
  String line2 = r.airOk  ? "Air " + String(r.airTempC, 1) + "C  " + String(r.humidity, 0) + "%RH"
                          : String("Air: no SHT40");
  String line3 = "Light " + String(r.lightPct, 0) + "%  " + String(r.lightFc, 0) + "fc";
  String line4 = String(wifiUp() ? "WiFi " : "WiFi down ") + (mqtt.connected() ? "MQTT ok" : "MQTT ...");
  String line5 = String("Sent ") + String((unsigned long)pubOk) + "  Queue " + String((unsigned)queue.size());
  String line6 = String("> ") + plant::statusText(alertMask);    // "> OK" or "> WATER ME"

  auto& display = iotDisplay();
  display.clearDisplay();
  display.setCursor(0, 0);
  display.println(line1);
  display.println(line2);
  display.println(line3);
  display.println(line4);
  display.println(line5);
  display.println();
  display.println(line6);
  display.display();
}

// ============================================================================================
// Serial console
// ============================================================================================

void printHelp() 
{
  Serial.println("Commands: HELP | STATUS | PUB (reading now) | FAST (10 s / 15 min period) | "
                 "WIFI (change Wi-Fi only) | PROVISION | FORGET (erase settings, asks first)");
}

// PROVISION and WIFI wait for a person to type, which can take longer than the watchdog allows.
// Stop watching this task first; both commands end in a reboot, which starts the watchdog again.
void pauseWatchdog()
{
  esp_task_wdt_delete(NULL);
}

void resumeWatchdog()
{
  esp_task_wdt_add(NULL);
}

// FORGET asks before it erases. While it waits for the answer the readings are not printed,
// so the question stays on the screen. Everything else keeps running (sensors, alerts, MQTT),
// and the question gives up after CONFIRM_TIMEOUT_MS: typing FORGET and walking away cannot
// stop the device or leave it silent.
constexpr uint32_t CONFIRM_TIMEOUT_MS = 30000;
bool forgetPending = false;
uint32_t forgetAskedMs = 0;

void handleCommand(String line) 
{
  line.trim();
  line.toUpperCase();
  if (line.length() == 0)
  {
    return;
  }
  if (forgetPending)
  {
    // This line is the answer to "Type YES to erase". Anything that is not YES cancels.
    forgetPending = false;
    if (line == "YES" || line == "FORGET YES")
    {
      goOfflineCleanly();
      forgetCredentials();
      Serial.println("Rebooting...");
      ESP.restart();
      return;
    }
    Serial.println("Cancelled, nothing was erased.");
    return;
  }
  if (line == "HELP")
  { 
    printHelp(); return; 
  }
  if (line == "STATUS") 
  {
    printNetStatus();
    Serial.print("  period: "); Serial.print(periodMs / 1000); Serial.println(" s");
    Serial.print("  readings taken: "); Serial.print(seqNo);
    Serial.print("  waiting in queue: "); Serial.print(queue.size());
    Serial.print("  dropped (queue full): "); Serial.println(queue.dropped());
    char alerts[120];
    plant::formatAlertList(alerts, sizeof alerts, alertMask);
    Serial.print("  status: "); Serial.print(plant::statusText(alertMask));
    Serial.print("  active alerts: "); Serial.println(alerts);
    return;
  }
  if (line == "PUB") 
  {
    // Take a reading now. It is sent right away if connected, otherwise it waits in the queue.
    captureRecord();
    lastCaptureMs = millis();
    return;
  }
  if (line == "FAST")
  {
    periodMs = (periodMs == PERIOD_NORMAL_MS) ? PERIOD_FAST_MS : PERIOD_NORMAL_MS;
    Serial.print("Publish period is now "); Serial.print(periodMs / 1000);
    Serial.println(" s (back to 15 min after a reboot).");
    // Send a reading now so the dashboard learns the new period (period_s) straight away.
    // Otherwise its "no data" check would still be using the old period.
    captureRecord();
    lastCaptureMs = millis();
    return;
  }
  if (line == "FORGET")
  {
    // Erasing takes the device offline until someone types the credentials in again, so one
    // word typed by accident (or by whoever plugs in) must not be enough.
    forgetPending = true;
    forgetAskedMs = millis();
    Serial.println();
    Serial.println("This erases the stored Wi-Fi and MQTT settings. The device then stays offline");
    Serial.println("until they are typed in again.");
    Serial.println("Type YES to erase, or NO to cancel. No answer in 30 s also cancels.");
    return;
  }
  if (line == "WIFI")
  {
    // Only reboot if something was saved. Blocks while it waits for typing, like PROVISION.
    pauseWatchdog();
    goOfflineCleanly();
    if (runWifiProvisioning())
    {
      Serial.println("Rebooting...");
      ESP.restart();
    }
    resumeWatchdog();                    // cancelled: carry on (netLoop reconnects by itself)
    return;
  }
  if (line == "PROVISION")
  { 
    pauseWatchdog();
    goOfflineCleanly(); 
    runProvisioning();   
    Serial.println("Rebooting..."); 
    ESP.restart(); 
    return; 
  }
  Serial.println("ERR unknown command. Type HELP");
}

void pollConsole() 
{
  static String buf;
  while (Serial.available()) 
  {
    char c = (char)Serial.read();
    if (c == '\r') continue;
    if (c == '\n') { handleCommand(buf); buf = ""; continue; }
    if (buf.length() < 60) buf += c;
  }
}

// ============================================================================================

void setup() 
{
  iotStartSerial("Plant Monitor + MQTT");
  iotInitI2C();                 // SDA 21, SCL 22
  iotInitSPI();                 // for the OLED
  iotInitDisplay();
  analogReadResolution(12);     // 0-4095
  pinMode(PHOTO_PIN, INPUT);
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);
  // tone() drives the buzzer with PWM channel 0. Set the channel up once here, otherwise the
  // first beep prints "LEDC is not initialized" on Serial.
  ledcSetup(0, 2000, 10);

  if (!beginSoilSensor()) Serial.println("Soil sensor NOT found. Check wiring and address.");
  if (!beginAirSensor())  Serial.println("SHT40 NOT found. Check wiring (address 0x44).");

  netSetup();                   // credentials + Wi-Fi + MQTT (plant.wifi.cpp)

  // Start the watchdog only now: netSetup() may sit in provisioning, waiting for a person.
  // From here on, loop() must call esp_task_wdt_reset() at least every WDT_TIMEOUT_S seconds,
  // otherwise the board reboots itself and reports "task_wdt" as the reset reason.
  esp_task_wdt_init(WDT_TIMEOUT_S, true);
  esp_task_wdt_add(NULL);

  printHelp();
}

void loop() 
{
  esp_task_wdt_reset();         // "still alive"
  pollConsole();
  netLoop();                    // keeps Wi-Fi and MQTT connected
  retryMissingSensors();

  static uint32_t lastCheck = 0;
  if (iotEvery(CHECK_MS, lastCheck)) 
  {
    latest = readSensors();
    updateAlerts(latest);
    drawReading(latest);
    static uint32_t lastPrint = 0;
    if (!forgetPending && iotEvery(PRINT_MS, lastPrint)) printReading(latest);
  }

  if (forgetPending && millis() - forgetAskedMs >= CONFIRM_TIMEOUT_MS)
  {
    forgetPending = false;
    Serial.println("No answer, nothing was erased.");
  }

  // First reading right after boot (so a restart shows up in the log at once), then every period.
  if (!firstCaptureDone || millis() - lastCaptureMs >= periodMs)
  {
    firstCaptureDone = true;
    lastCaptureMs = millis();
    captureRecord();
  }

  publishPendingAlerts();
  drainQueue();
}
