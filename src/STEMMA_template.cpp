// /*
//   Adafruit STEMMA Soil Sensor (product 4026) on ESP32, Arduino framework.

//   Library: "Adafruit seesaw Library" (Library Manager, or lib_deps in PlatformIO).

//   Wiring (3.3V logic):
//     VIN -> 3V3   GND -> GND   SDA -> GPIO 21   SCL -> GPIO 22
//   (21/22 are the default I2C pins on most ESP32 dev boards. Check yours.)
// */

// #include <Arduino.h>   // needed for PlatformIO, harmless in Arduino IDE
// #include <Wire.h>
// #include "Adafruit_seesaw.h"

// // Only needed if your board uses different I2C pins than the default 21/22.
// // #define I2C_SDA 21
// // #define I2C_SCL 22

// const uint8_t SENSOR_ADDR = 0x36;            // 0x36-0x39 depending on address jumpers
// const unsigned long READ_INTERVAL_MS = 2000;

// // Rough calibration: ~200 (very dry) to ~2000 (very wet).
// // Measure YOUR sensor in dry air and in water, then update these.
// const int RAW_DRY = 200;
// const int RAW_WET = 2000;

// Adafruit_seesaw soilSensor;
// bool soilSensorOk = false;
// unsigned long lastRead = 0;

// float rawToPercent(uint16_t raw) {
//   float pct = (float)((int)raw - RAW_DRY) / (RAW_WET - RAW_DRY) * 100.0f;
//   return constrain(pct, 0.0f, 100.0f);
// }

// void setup() {
//   Serial.begin(115200);
//   delay(500);  // let the serial monitor connect

//   // Wire.setPins(I2C_SDA, I2C_SCL);  // uncomment if using non-default pins (before begin)

//   soilSensorOk = soilSensor.begin(SENSOR_ADDR);
//   if (soilSensorOk) {
//     Serial.print("Soil sensor found, seesaw version: ");
//     Serial.println(soilSensor.getVersion(), HEX);
//   } else {
//     Serial.println("Soil sensor NOT found. Check wiring and address.");
//   }
// }

// void loop() {
//   // Non-blocking timing so other sensors can be read in the same loop later.
//   if (millis() - lastRead >= READ_INTERVAL_MS) {
//     lastRead = millis();

//     if (soilSensorOk) {
//       uint16_t raw = soilSensor.touchRead(0);   // capacitive moisture
//       float tempC = soilSensor.getTemp();       // onboard temp, ~±1 C

//       Serial.printf("moisture: %u raw (%.0f%%)  temp: %.1f C\n",
//                     raw, rawToPercent(raw), tempC);
//     }
//   }

//   // ...read your other sensors here...
// }