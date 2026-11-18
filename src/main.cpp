#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>                // only for WiFi.RSSI() in the telemetry JSON
#include "Adafruit_seesaw.h"
#include "Adafruit_SHT4x.h"
#include "iot_common.h"          // also pulls in iot_pins.h
#include "iot_display.h"
#include "plant_wifi.h"           // Wi-Fi + MQTT + credentials (plant_net.cpp)

// Plant monitor + MQTT over TLS (EMQX Cloud) -> Node-RED
//
//   Soil (seesaw 0x36) + SHT40 (0x44) + photoresistor (GPIO34)
//        --> ESP32 --(Wi-Fi, TLS, MQTT, 8883)--> EMQX Cloud --> Node-RED dashboard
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

// Publish period.
//   86,400,000 / 10,000 = 8,640 messages/day  (72 h = 25,920 messages)
constexpr uint32_t PERIOD_MS = 10000;
constexpr uint32_t PRINT_MS  = 5000;    // Serial printout + OLED refresh

// ---------------- Sensor settings ----------------
const uint8_t SOIL_ADDR = 0x36;
const int PHOTO_PIN = 34;           // same pin as IoTPins::POT_ADC: don't wire the pot too
const uint16_t RAW_DRY = 200;
const uint16_t RAW_WET = 2000;

// temperature thresholds, in Celsius (compared against r.airTempC)
const float TOO_HOT  = 90.0f;   // ~90 F
const float TOO_COLD = 50.0f;   // ~50 F

// humidity thresholds, most house plants' environment should be in this range threholds
const float HUMID_LOW_THRESHOLD = 60.0f;
const float HUMIT_HIGH_THRESHOLD = 70.0f;

// double check: light/brightness thresholds 
const uint16_t PHOTORESISTOR_OHMS = 10000;
const uint32_t tooBright = 10000; // direct sunlight
const uint32_t tooDark = 500; // may be too strict, but that's the general lower bound for houseplants 
const float resistanceAtTen = 15000.0; // the resistance the LDR feels at 10 lux
const float GAMMA = 0.7;
const float luxToFC = 10.764;

// soil moisture threshold. this is a very generic threshold tailored for most house plants
const float TOO_DRY = 21.0f;
const float TOO_WET = 40.0f;

Adafruit_seesaw soilSensor;
bool soilSensorOk = false;
Adafruit_SHT4x sht4 = Adafruit_SHT4x();
bool shtOk = false;

uint32_t seqNo = 0;      // message counter: gaps in seq = lost messages

// ============================================================================================
// Sensorsr
// ============================================================================================

struct Reading 
{
  bool soilOk = false, airOk = false;
  uint16_t soilRaw = 0;
  float soilPct = 0, soilTempC = 0;
  float airTempC = 0, humidity = 0;
  int lightRaw = 0;
  float lightPct = 0;
  int fcBrightness = 0;
};

float rawSoilToPercent(uint16_t raw) 
{
  float pct = (float)((int)raw - RAW_DRY) / (RAW_WET - RAW_DRY) * 100.0f;
  return constrain(pct, 0.0f, 100.0f);
}

// turns a light reading into a Lux value
// accomplished via the Power-law approximation
// with a gamma of 0.7
float lightToPercent(int raw) 
{
  return (raw / 4095.0f) * 100.0f; // measured in percentage
  // 100% brightness means it's really bright
  // 0% brightness probably means it's pitch black
}

int brightnessLevel(int raw)
{
  float vOut = (raw / 4096.0) * 3.3;

  // calculates light dependent resistance of the photoresistor
  float rLDR = PHOTORESISTOR_OHMS * ((3.3 - vOut) / vOut);

  return (pow((resistanceAtTen / rLDR), (1 / GAMMA)) * 10.0) / luxToFC;
}
Reading readSensors() 
{
  Reading r;
  if (soilSensorOk) 
  {
    r.soilRaw   = soilSensor.touchRead(0);
    r.soilPct   = rawSoilToPercent(r.soilRaw);
    r.soilTempC = soilSensor.getTemp();
    r.soilOk    = true;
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
  r.lightPct = lightToPercent(r.lightRaw);
  r.fcBrightness = brightnessLevel(r.lightRaw);
  return r;
}

void printReading(const Reading& r) 
{
  if (r.soilOk) 
  {
    Serial.printf("Soil Moisture: %u raw (%.0f%%) | Soil Temp: %.1f C\n",
                  r.soilRaw, r.soilPct, r.soilTempC);
  }
  if (r.airOk) 
  {
    Serial.printf("Air Temp: %.1f C | Humidity: %.1f%% RH\n", r.airTempC, r.humidity);

    if (r.airTempC >= TOO_HOT) 
    {
      Serial.printf("%.1f C: Environment is too hot! Move the plant to somewhere cooler.\n", r.airTempC);
    } 
    else if (r.airTempC <= TOO_COLD) 
    {
      Serial.printf("%.1f C: Environment is too cold! Move the plant to somewhere warmer.\n", r.airTempC);
    }
  } 
  else if (shtOk) 
  {
    Serial.println("SHT40 read failed.");
  }
  Serial.printf("Light: %d raw | Brightness: %.1f%% | in foot candles: %d\n", r.lightRaw, r.lightPct, r.fcBrightness);
  Serial.println("---------------------------");
}

// 128x64 OLED, size-1 text: ~21 characters per line.
void drawReading(const Reading& r) 
{
  String line1 = r.soilOk ? "Soil " + String(r.soilPct, 0) + "%  " + String(r.soilTempC, 1) + "C"
                          : String("Soil: no sensor");
  String line2 = r.airOk  ? "Air " + String(r.airTempC, 1) + "C  " + String(r.humidity, 0) + "%RH"
                          : String("Air: no SHT40");
  String line3 = "Light " + String(r.lightPct, 0) + "%";
  String line4 = String(wifiUp() ? "WiFi " : "WiFi down ") + (mqtt.connected() ? "MQTT ok" : "MQTT ...")
               + " " + String((unsigned long)pubOk);
  iotDisplayLines(line1, line2, line3, line4);
}

// Format a float, or JSON null if the sensor is missing.
void fmt(char* out, size_t n, bool ok, float v, const char* f = "%.2f") 
{
  if(ok)
  {
    snprintf(out, n, f, v); 
  }
  else
  {
    snprintf(out, n, "null");
  }
}

bool publishTelemetry() 
{
  if (!mqtt.connected())
  {
    return false;
  }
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

void printHelp() 
{
  Serial.println("Commands: HELP | STATUS | PUB (publish now) | PROVISION | FORGET");
}

void handleCommand(String line) 
{
  line.trim();
  line.toUpperCase();
  if (line.length() == 0)
  {
    return;
  }
  if (line == "HELP")
  { 
    printHelp(); return; 
  }
  if (line == "STATUS") 
  {
    printNetStatus();
    Serial.print("  period: "); Serial.print(PERIOD_MS); Serial.println(" ms");
    return;
  }
  if (line == "PUB") 
  {
    if (!mqtt.connected()) { Serial.println("ERR not connected to the broker"); return; }
    if (publishTelemetry()) pubOk++; else pubFail++;
    return;
  }
  if (line == "FORGET")
  { 
    goOfflineCleanly(); 
    forgetCredentials(); 
    Serial.println("Rebooting..."); 
    ESP.restart(); 
    return; 
  }
  if (line == "PROVISION")
  { 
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

  // Soil sensor
  soilSensorOk = soilSensor.begin(SOIL_ADDR);
  if (soilSensorOk) { Serial.print("Soil sensor found, seesaw version: "); Serial.println(soilSensor.getVersion(), HEX); }
  else Serial.println("Soil sensor NOT found. Check wiring and address.");

  // SHT40
  shtOk = sht4.begin(&Wire);
  if (shtOk) 
  {
    Serial.print("SHT40 found, serial number: 0x"); Serial.println(sht4.readSerial(), HEX);
    sht4.setPrecision(SHT4X_HIGH_PRECISION);
    sht4.setHeater(SHT4X_NO_HEATER);
  } 
  else
  {
    Serial.println("SHT40 NOT found. Check wiring (address 0x44).");
  }

  netSetup();                   // credentials + Wi-Fi + MQTT (plant_net.cpp)
  printHelp();
}

void loop() 
{
  pollConsole();
  netLoop();                    // keeps Wi-Fi and MQTT connected

  static uint32_t lastPrint = 0;
  if (iotEvery(PRINT_MS, lastPrint)) 
  {
    Reading r = readSensors();
    printReading(r);
    drawReading(r);
  }

  static uint32_t lastPub = 0;
  if (iotEvery(PERIOD_MS, lastPub)) 
  {
    if (mqtt.connected()) 
    { 
      if (publishTelemetry())
      {
        pubOk++; 
      }
      else
      {
        pubFail++; 
      }
    }   
  }
}