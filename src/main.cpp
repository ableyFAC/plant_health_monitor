
#include <Arduino.h>
#include <Wire.h>
#include "Adafruit_seesaw.h"
#include "Adafruit_SHT4x.h"

// Soil sensor configuration
const uint8_t SENSOR_ADDR = 0x36;
const unsigned long READ_INTERVAL_MS = 2000;

// Photoresistor configuration
const int PHOTO_PIN = 34;  // ESP32 ADC pin

// Soil moisture calibration
const int RAW_DRY = 200;
const int RAW_WET = 2000;

// temperature thresholds, in fahrenheit
const float TOO_HOT = 90.0f;
const float TOO_COLD = 50.0f;

// finish: humidity thresholds

// finish: light/brightness thresholds

// finish: soil moisture threshold

Adafruit_seesaw soilSensor;
bool soilSensorOk = false;

// SHT40 air temperature / humidity sensor (I2C address 0x44, shares bus with seesaw)
Adafruit_SHT4x sht4 = Adafruit_SHT4x();
bool shtOk = false;

unsigned long lastRead = 0;

// Convert soil sensor raw reading to percentage
float rawToPercent(uint16_t raw) 
{
  float pct = (float)((int)raw - RAW_DRY) /
              (RAW_WET - RAW_DRY) * 100.0f;

  return constrain(pct, 0.0f, 100.0f);
}

// Convert photoresistor reading to approximate brightness percentage
float lightToPercent(int raw) 
{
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

  if (soilSensorOk) 
  {
    Serial.print("Soil sensor found, seesaw version: ");
    Serial.println(soilSensor.getVersion(), HEX);
  } 
  else 
  {
    Serial.println("Soil sensor NOT found. Check wiring and address.");
  }

  // Initialize SHT40
  shtOk = sht4.begin(&Wire);

  if (shtOk) 
  {
    Serial.print("SHT40 found, serial number: 0x");
    Serial.println(sht4.readSerial(), HEX);
    sht4.setPrecision(SHT4X_HIGH_PRECISION);
    sht4.setHeater(SHT4X_NO_HEATER);
  } 
  else 
  {
    Serial.println("SHT40 NOT found. Check wiring (address 0x44).");
  }

  Serial.println("Photoresistor initialized.");
}

void loop() {
  if (millis() - lastRead >= READ_INTERVAL_MS) 
  {
    lastRead = millis();

    // Read soil sensor
    if (soilSensorOk) 
    {
      uint16_t raw = soilSensor.touchRead(0);
      float tempF = (soilSensor.getTemp() * 9/5) + 32.0;

      if(tempF >= TOO_HOT)
      {
        Serial.printf("$f: Environment is too hot! Move the plant to somewhere cooler.\n", tempF);
      }
      else if(tempF <= TOO_COLD)
      {
        Serial.printf("$f: Environment is too cold! Move the plant to somewhere warmer.\n", tempF);
      }

      Serial.printf(
        "Soil Moisture: %u raw (%.0f%%) | Soil Temp: %.1f C\n",
        raw, rawToPercent(raw), tempF
      );
    }

    // Read SHT40 (just humidity)
    if (shtOk) {
      sensors_event_t humidity;

      if (sht4.getEvent(&humidity, nullptr)) {
        Serial.printf(
          "Humidity: %.1f%% RH\n",humidity.relative_humidity);
      } else {
        Serial.println("SHT40 read failed.");
      }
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
