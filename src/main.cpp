
#include <Arduino.h>
#include <Wire.h>
#include "Adafruit_seesaw.h"

// Soil sensor configuration
const uint8_t SENSOR_ADDR = 0x36;
const unsigned long READ_INTERVAL_MS = 2000;

// Photoresistor configuration
const int PHOTO_PIN = 34;  // ESP32 ADC pin

// Soil moisture calibration
const int RAW_DRY = 200;
const int RAW_WET = 2000;

Adafruit_seesaw soilSensor;
bool soilSensorOk = false;

unsigned long lastRead = 0;

// Convert soil sensor raw reading to percentage
float rawToPercent(uint16_t raw) {
  float pct = (float)((int)raw - RAW_DRY) /
              (RAW_WET - RAW_DRY) * 100.0f;

  return constrain(pct, 0.0f, 100.0f);
}

// Convert photoresistor reading to approximate brightness percentage
float lightToPercent(int raw) {
  return (raw / 4095.0f) * 100.0f;
}

void setup() {
  Serial.begin(115200);
  delay(500);

  // Initialize I2C
  Wire.begin(21, 22);

  // Initialize photoresistor ADC
  analogReadResolution(12);  // 0-4095

  // Initialize soil sensor
  soilSensorOk = soilSensor.begin(SENSOR_ADDR);

  if (soilSensorOk) {
    Serial.print("Soil sensor found, seesaw version: ");
    Serial.println(soilSensor.getVersion(), HEX);
  } else {
    Serial.println("Soil sensor NOT found. Check wiring and address.");
  }

  Serial.println("Photoresistor initialized.");
}

void loop() {
  if (millis() - lastRead >= READ_INTERVAL_MS) {
    lastRead = millis();

    // Read soil sensor
    if (soilSensorOk) {
      uint16_t raw = soilSensor.touchRead(0);
      float tempC = soilSensor.getTemp();

      Serial.printf(
        "Soil Moisture: %u raw (%.0f%%) | Soil Temp: %.1f C\n",
        raw, rawToPercent(raw), tempC
      );
    }

    // Read photoresistor
    int lightRaw = analogRead(PHOTO_PIN);
    float brightness = lightToPercent(lightRaw);

    Serial.printf(
      "Light: %d raw | Brightness: %.1f%%\n",
      lightRaw, brightness
    );

    Serial.println("---------------------------");
  }
}
