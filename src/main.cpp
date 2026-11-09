#include <Arduino.h>
#include <Wifi.h>
#include "adafruit_seesaw.h"

// pin numbers are temporary

#define BAUD_RATE 115200
#define SOIL_SENSER_PIN 1
#define DHT22_PIN 2
#define PHOTORESISTOR_PIN 3

Adafruit_seesaw soilSensor;

// put function declarations here:

void setup() 
{
  // put your setup code here, to run once:
  Serial.begin(BAUD_RATE);
}

void loop() 
{
  // put your main code here, to run repeatedly:

  float temp = soilSensor.getTemp();
  float moisture = soilSensor.touchRead(0);
}
