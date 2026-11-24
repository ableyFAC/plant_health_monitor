#pragma once
#include <stddef.h>
#include <stdint.h>

// Plant monitor logic that does not touch hardware: unit conversions, alert thresholds,
// the telemetry/alert JSON, and the offline queue.
//
// Nothing in here includes Arduino.h, so the same code is compiled into the firmware and into
// the unit tests that run on a laptop (pio test -e native).

namespace plant {

// ---------------------------------------------------------------------------------------------
// Conversions
// ---------------------------------------------------------------------------------------------

// STEMMA soil sensor capacitance reading: about 200 in dry air, about 2000 in water.
constexpr uint16_t SOIL_RAW_DRY = 200;
constexpr uint16_t SOIL_RAW_WET = 2000;

// Photoresistor voltage divider: LDR from 3.3 V to the ADC pin, fixed resistor from the pin to GND.
constexpr float LIGHT_FIXED_OHMS    = 10000.0f;  // the fixed resistor
constexpr float LIGHT_OHMS_AT_10LUX = 15000.0f;  // LDR resistance at 10 lux (datasheet)
constexpr float LIGHT_GAMMA         = 0.7f;      // LDR gamma (datasheet)
constexpr float LUX_PER_FOOTCANDLE  = 10.764f;
constexpr float LIGHT_FC_MAX        = 99999.0f;  // cap, the formula explodes near full scale

float soilRawToPercent(uint16_t raw);   // 0..100, clamped
float lightRawToPercent(int raw);       // 0..100 of the 12-bit ADC range
float lightRawToFootCandles(int raw);   // rough estimate from the LDR power law
float cToF(float c);

// ---------------------------------------------------------------------------------------------
// Readings and alerts
// ---------------------------------------------------------------------------------------------

struct Reading {
  bool soilOk = false, airOk = false;   // false = sensor missing or the read failed
  uint16_t soilRaw = 0;
  float soilPct = 0, soilTempC = 0;
  float airTempC = 0, humidity = 0;
  int lightRaw = 0;
  float lightPct = 0, lightFc = 0;
};

// Generic house-plant limits (sources are listed in the README).
// Each alert turns on when the reading passes its limit and turns off only after the reading
// comes back by the hysteresis margin, so a value sitting on the limit does not flap.
//
// Temperature follows the sources. Soil, humidity and light were set from what this device
// actually measured on 2026-11-23, because with the first values (soil 21 %, humidity 60 %,
// light 500 fc) those alerts were on all the time with a watered plant in a normal room:
//   humidity: the room read 49-52 %, which is ordinary indoor air, so "dry" now means 30 %.
//   light:    the foot-candle value is an estimate from a photoresistor and reads far lower
//             than a real light meter. Lit room 2.9, sensor covered by a hand 0.6, phone
//             flashlight on it = ADC full scale. The limits are in those sensor units.
//   soil:     dry soil read 15 %. After watering it read 27 %, and about 20 % once the water
//             had settled. The first limit (21 %) was above that, so the alert never went
//             away. 17 % raises below the settled value and clears at 19 %, still under it.
struct Thresholds {
  float tooHotF     = 90.0f;     // air temperature, Fahrenheit
  float tooColdF    = 50.0f;
  float humidLow    = 30.0f;     // relative humidity, %
  float humidHigh   = 70.0f;
  float soilDryPct  = 17.0f;     // soil moisture, % of the dry..wet range
  float soilWetPct  = 40.0f;
  float darkFc      = 1.0f;      // light, estimated foot candles (see above)
  float brightFc    = 100.0f;    // about 95 % of the ADC range: direct strong light

  float tempHystF     = 1.0f;
  float humidHyst     = 2.0f;
  float soilHyst      = 2.0f;
  float lightHystFrac = 0.10f;   // 10 % of the limit
};

// One bit per alert. The order is also the priority for the one-line status on the OLED.
enum AlertBit : uint8_t {
  ALERT_SOIL_DRY = 0,
  ALERT_SOIL_WET,
  ALERT_TOO_HOT,
  ALERT_TOO_COLD,
  ALERT_AIR_DRY,
  ALERT_AIR_HUMID,
  ALERT_TOO_DARK,
  ALERT_TOO_BRIGHT,
  ALERT_COUNT
};

constexpr uint8_t alertBitMask(uint8_t bit) { return (uint8_t)(1u << bit); }

const char* alertName(uint8_t bit);     // "soil_dry": the "type" field of an alert message
const char* alertAdvice(uint8_t bit);   // "WATER ME": what the OLED tells the person

// Which alerts are active for this reading. previousMask is the result of the last call and is
// what gives the hysteresis. A sensor without a reading (missing, or one failed read) neither
// raises nor clears its alerts: they keep their previous state until a real value arrives, so a
// single I2C glitch does not make an alert flap.
uint8_t evaluateAlerts(const Reading& r, const Thresholds& t, uint8_t previousMask);

// The reading the alert is about. NaN when that sensor has no reading (sent as JSON null).
float alertValue(uint8_t bit, const Reading& r);
float alertThreshold(uint8_t bit, const Thresholds& t);  // the limit it is compared against

// "OK" when nothing is active, otherwise the advice for the highest-priority alert.
const char* statusText(uint8_t mask);

// ---------------------------------------------------------------------------------------------
// Telemetry
// ---------------------------------------------------------------------------------------------

// One measurement, kept in the offline queue until the broker has it.
struct Record {
  uint32_t seq = 0;        // counts readings since boot, starts at 1
  uint32_t ts = 0;         // Unix time when it was taken, 0 = clock not set yet
  uint32_t uptimeS = 0;    // seconds since boot when it was taken
  uint16_t soilRaw = 0;
  uint16_t lightRaw = 0;
  float soilTempC = 0, airTempC = 0, humidity = 0;
  int8_t rssi = 0;         // dBm, 0 = no Wi-Fi link at that moment
  uint8_t alerts = 0;      // alert bits active at that moment
  bool soilOk = false, airOk = false;
};

// Values that describe the device, not one reading. Filled in when the message is sent.
struct TelemetryMeta {
  const char* deviceId = "";
  const char* resetReason = "";  // why the board last restarted
  uint32_t boot = 0;             // boot counter kept in NVS
  uint32_t periodS = 0;          // publish period right now
  uint32_t nowTs = 0;            // Unix time now, 0 = clock not set
  uint32_t nowUptimeS = 0;
  uint32_t mqttConnects = 0;     // broker connections since boot
  uint32_t dropped = 0;          // readings lost because the queue was full
};

// Time the reading was taken. If the clock was not set then but is now, work it out from uptime.
uint32_t resolveTimestamp(const Record& rec, uint32_t nowTs, uint32_t nowUptimeS);

// Write the alert names for a mask as a JSON array, e.g. ["soil_dry","too_dark"].
// Returns the length, or -1 if it does not fit.
int formatAlertList(char* buf, size_t n, uint8_t mask);

// Write one telemetry message. Returns the length, or -1 if it does not fit in buf.
int formatTelemetry(char* buf, size_t n, const Record& rec, const TelemetryMeta& meta);

// Write one alert message. Returns the length, or -1 if it does not fit in buf.
int formatAlert(char* buf, size_t n, const char* deviceId, const char* type, bool active,
                float value, float threshold, uint32_t ts);

// ---------------------------------------------------------------------------------------------
// Offline queue
// ---------------------------------------------------------------------------------------------

// Fixed-size FIFO in RAM. Readings wait here until they are handed to the broker connection, so
// readings taken during a Wi-Fi or broker outage are sent afterwards. When it is full the oldest
// reading is thrown away and counted. 288 readings = 72 hours at one reading every 15 minutes.
// Not a guarantee: the queue is lost on reboot (RAM only), and MQTT QoS 0 means a reading written
// to a connection that has just died is gone. The seq numbers make both kinds of loss visible.
class RecordQueue {
 public:
  static constexpr size_t CAPACITY = 288;

  bool push(const Record& rec);     // false = it was full and the oldest reading was dropped
  bool peek(Record& out) const;     // oldest reading, false if empty
  void pop();                       // remove the oldest reading
  size_t size() const { return count_; }
  bool empty() const { return count_ == 0; }
  uint32_t dropped() const { return dropped_; }

 private:
  Record items_[CAPACITY];
  size_t head_ = 0;      // index of the oldest reading
  size_t count_ = 0;
  uint32_t dropped_ = 0;
};

}  // namespace plant
