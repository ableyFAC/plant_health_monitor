/*
  Plant health monitor: STEMMA soil sensor + DHT22 on ESP32 (Arduino framework).

  Libraries (Library Manager, or lib_deps in PlatformIO):
    - Adafruit seesaw Library
    - DHT sensor library (Adafruit)
    - Adafruit Unified Sensor

  Wiring:
    STEMMA soil: VIN -> 3V3, GND -> GND, SDA -> GPIO 21, SCL -> GPIO 22
    DHT22:       VCC -> 3V3, GND -> GND, DATA -> GPIO 4
                 (bare 4-pin DHT22 needs a 10k resistor between VCC and DATA;
                  3-pin breakout boards already have it)
*/

#include <Arduino.h>
#include <Wire.h>
#include "Adafruit_seesaw.h"
#include "DHT.h"

// ---------- Pins / config ----------
#define DHT_PIN   4
#define DHT_TYPE  DHT22
// #define I2C_SDA 21
// #define I2C_SCL 22

const uint8_t SOIL_ADDR = 0x36;               // 0x36-0x39 depending on address jumpers
const unsigned long READ_INTERVAL_MS = 2000;  // DHT22 needs at least 2 s between reads

// Soil calibration: measure in dry air and in water, then update.
const int RAW_DRY = 200;
const int RAW_WET = 2000;

// ---------- Globals ----------
Adafruit_seesaw soilSensor;
DHT dht(DHT_PIN, DHT_TYPE);
bool soilOk = false;
unsigned long lastRead = 0;

float rawToPercent(uint16_t raw) {
  float pct = (float)((int)raw - RAW_DRY) / (RAW_WET - RAW_DRY) * 100.0f;
  return constrain(pct, 0.0f, 100.0f);
}

void setup() {
  Serial.begin(115200);
  delay(500);

  // Wire.setPins(I2C_SDA, I2C_SCL);  // uncomment if using non-default I2C pins

  soilOk = soilSensor.begin(SOIL_ADDR);
  Serial.println(soilOk ? "Soil sensor found." : "Soil sensor NOT found. Check wiring/address.");

  dht.begin();
  Serial.println("DHT22 started.");
}

void loop() {
  if (millis() - lastRead < READ_INTERVAL_MS) return;
  lastRead = millis();

  // --- Soil sensor ---
  if (soilOk) {
    uint16_t raw = soilSensor.touchRead(0);
    float soilTempC = soilSensor.getTemp();
    Serial.printf("Soil:  moisture %u raw (%.0f%%)  soil temp %.1f C\n",
                  raw, rawToPercent(raw), soilTempC);
  }

  // --- DHT22 ---
  float humidity = dht.readHumidity();
  float airTempC = dht.readTemperature();   // Celsius
  if (isnan(humidity) || isnan(airTempC)) {
    Serial.println("Air:   DHT22 read failed. Check wiring/pull-up resistor.");
  } else {
    Serial.printf("Air:   %.1f C  humidity %.1f%%\n", airTempC, humidity);
  }

  Serial.println();
}