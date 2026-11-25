#pragma once
#include <Arduino.h>
#include <Wire.h>
#include "iot_pins.h"

inline void iotStartSerial(const char* activityName) {
  Serial.begin(115200);
  delay(600);
  Serial.println();
  Serial.println("========================================");
  Serial.print("IoT@UCI Activity: ");
  Serial.println(activityName);
  Serial.println("========================================");
}

inline void iotInitI2C() {
  Wire.begin(IoTPins::I2C_SDA, IoTPins::I2C_SCL);
}

// True once every intervalMs. lastMs is the caller's own timestamp, so loop() is never blocked.
inline bool iotEvery(uint32_t intervalMs, uint32_t& lastMs) {
  const uint32_t now = millis();
  if (now - lastMs >= intervalMs) {
    lastMs = now;
    return true;
  }
  return false;
}
