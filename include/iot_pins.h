#pragma once
#include <Arduino.h>

// Pins the plant monitor uses on the ESP32 DevKit V1 (ESP32-WROOM-32).

namespace IoTPins {
  // Blue LED on the board itself. Lit while the soil is dry.
  constexpr uint8_t ONBOARD_LED = 2;

  // I2C bus: STEMMA soil sensor (0x36) and SHT40 (0x44).
  constexpr uint8_t I2C_SDA     = 21;
  constexpr uint8_t I2C_SCL     = 22;

  // Photoresistor voltage divider. GPIO34 is on ADC1: the ADC2 pins cannot be read while
  // Wi-Fi is on. It is input-only, which is all an analog input needs.
  constexpr uint8_t PHOTO_ADC   = 34;
}
