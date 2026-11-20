#include "plant_logic.h"

#include <math.h>
#include <stdio.h>

namespace plant {

// ---------------------------------------------------------------------------------------------
// Conversions
// ---------------------------------------------------------------------------------------------

static float clampf(float v, float lo, float hi) {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

float soilRawToPercent(uint16_t raw) {
  // Work in signed numbers: raw is unsigned, so raw - SOIL_RAW_DRY would wrap around below 200.
  const float pct = (float)((int)raw - (int)SOIL_RAW_DRY) /
                    (float)((int)SOIL_RAW_WET - (int)SOIL_RAW_DRY) * 100.0f;
  return clampf(pct, 0.0f, 100.0f);
}

float lightRawToPercent(int raw) {
  return clampf((float)raw / 4095.0f * 100.0f, 0.0f, 100.0f);
}

float lightRawToFootCandles(int raw) {
  if (raw <= 0) return 0.0f;                       // 0 V on the pin: no light (and avoids / 0)
  if (raw >= 4095) return LIGHT_FC_MAX;            // ADC saturated
  const float vOut = ((float)raw / 4096.0f) * 3.3f;
  // Voltage divider solved for the LDR:  vOut = 3.3 * Rfixed / (Rldr + Rfixed)
  const float rLdr = LIGHT_FIXED_OHMS * ((3.3f - vOut) / vOut);
  // LDR power law:  lux = 10 * (R10 / Rldr) ^ (1 / gamma)
  const float lux = powf(LIGHT_OHMS_AT_10LUX / rLdr, 1.0f / LIGHT_GAMMA) * 10.0f;
  return clampf(lux / LUX_PER_FOOTCANDLE, 0.0f, LIGHT_FC_MAX);
}

float cToF(float c) {
  return c * 9.0f / 5.0f + 32.0f;
}

// ---------------------------------------------------------------------------------------------
// Alerts
// ---------------------------------------------------------------------------------------------

static const char* const ALERT_NAMES[ALERT_COUNT] = {
    "soil_dry", "soil_wet", "too_hot", "too_cold", "air_dry", "air_humid", "too_dark", "too_bright"};

static const char* const ALERT_ADVICE[ALERT_COUNT] = {
    "WATER ME", "TOO WET", "TOO HOT", "TOO COLD", "AIR DRY", "AIR HUMID", "MORE LIGHT", "LESS LIGHT"};

const char* alertName(uint8_t bit) {
  return bit < ALERT_COUNT ? ALERT_NAMES[bit] : "unknown";
}

const char* alertAdvice(uint8_t bit) {
  return bit < ALERT_COUNT ? ALERT_ADVICE[bit] : "?";
}

// "Below the limit" with hysteresis: once active, stay active until value > limit + margin.
static bool belowLimit(float value, float limit, float margin, bool wasActive) {
  return wasActive ? (value <= limit + margin) : (value <= limit);
}

// "Above the limit" with hysteresis: once active, stay active until value < limit - margin.
static bool aboveLimit(float value, float limit, float margin, bool wasActive) {
  return wasActive ? (value >= limit - margin) : (value >= limit);
}

uint8_t evaluateAlerts(const Reading& r, const Thresholds& t, uint8_t previousMask) {
  uint8_t mask = 0;
  const auto was = [previousMask](uint8_t bit) { return (previousMask & alertBitMask(bit)) != 0; };
  const auto set = [&mask](uint8_t bit, bool on) { if (on) mask |= alertBitMask(bit); };

  if (r.soilOk) {
    set(ALERT_SOIL_DRY, belowLimit(r.soilPct, t.soilDryPct, t.soilHyst, was(ALERT_SOIL_DRY)));
    set(ALERT_SOIL_WET, aboveLimit(r.soilPct, t.soilWetPct, t.soilHyst, was(ALERT_SOIL_WET)));
  } else {
    // No soil reading this time: keep whatever the soil alerts were.
    mask |= previousMask & (alertBitMask(ALERT_SOIL_DRY) | alertBitMask(ALERT_SOIL_WET));
  }
  if (r.airOk) {
    const float tempF = cToF(r.airTempC);   // the limits are in Fahrenheit, the sensor is in Celsius
    set(ALERT_TOO_HOT,   aboveLimit(tempF, t.tooHotF,  t.tempHystF, was(ALERT_TOO_HOT)));
    set(ALERT_TOO_COLD,  belowLimit(tempF, t.tooColdF, t.tempHystF, was(ALERT_TOO_COLD)));
    set(ALERT_AIR_DRY,   belowLimit(r.humidity, t.humidLow,  t.humidHyst, was(ALERT_AIR_DRY)));
    set(ALERT_AIR_HUMID, aboveLimit(r.humidity, t.humidHigh, t.humidHyst, was(ALERT_AIR_HUMID)));
  } else {
    mask |= previousMask & (alertBitMask(ALERT_TOO_HOT) | alertBitMask(ALERT_TOO_COLD) |
                            alertBitMask(ALERT_AIR_DRY) | alertBitMask(ALERT_AIR_HUMID));
  }
  // The photoresistor has no "missing" state: an unconnected pin just reads some voltage.
  set(ALERT_TOO_DARK,   belowLimit(r.lightFc, t.darkFc,   t.darkFc * t.lightHystFrac,   was(ALERT_TOO_DARK)));
  set(ALERT_TOO_BRIGHT, aboveLimit(r.lightFc, t.brightFc, t.brightFc * t.lightHystFrac, was(ALERT_TOO_BRIGHT)));
  return mask;
}

float alertValue(uint8_t bit, const Reading& r) {
  switch (bit) {
    case ALERT_SOIL_DRY:
    case ALERT_SOIL_WET:   return r.soilOk ? r.soilPct : NAN;
    case ALERT_TOO_HOT:
    case ALERT_TOO_COLD:   return r.airOk ? cToF(r.airTempC) : NAN;
    case ALERT_AIR_DRY:
    case ALERT_AIR_HUMID:  return r.airOk ? r.humidity : NAN;
    case ALERT_TOO_DARK:
    case ALERT_TOO_BRIGHT: return r.lightFc;
    default:               return 0.0f;
  }
}

float alertThreshold(uint8_t bit, const Thresholds& t) {
  switch (bit) {
    case ALERT_SOIL_DRY:   return t.soilDryPct;
    case ALERT_SOIL_WET:   return t.soilWetPct;
    case ALERT_TOO_HOT:    return t.tooHotF;
    case ALERT_TOO_COLD:   return t.tooColdF;
    case ALERT_AIR_DRY:    return t.humidLow;
    case ALERT_AIR_HUMID:  return t.humidHigh;
    case ALERT_TOO_DARK:   return t.darkFc;
    case ALERT_TOO_BRIGHT: return t.brightFc;
    default:               return 0.0f;
  }
}

const char* statusText(uint8_t mask) {
  for (uint8_t bit = 0; bit < ALERT_COUNT; bit++) {
    if (mask & alertBitMask(bit)) return alertAdvice(bit);
  }
  return "OK";
}

// ---------------------------------------------------------------------------------------------
// Telemetry
// ---------------------------------------------------------------------------------------------

uint32_t resolveTimestamp(const Record& rec, uint32_t nowTs, uint32_t nowUptimeS) {
  if (rec.ts != 0) return rec.ts;
  if (nowTs == 0) return 0;
  const uint32_t ageS = nowUptimeS >= rec.uptimeS ? nowUptimeS - rec.uptimeS : 0;
  return nowTs > ageS ? nowTs - ageS : 0;
}

// Small helper that appends to a buffer and remembers if it ever ran out of room.
struct Writer {
  char* buf;
  size_t cap;
  size_t len = 0;
  bool ok = true;

  Writer(char* b, size_t n) : buf(b), cap(n) {
    if (cap == 0) ok = false; else buf[0] = '\0';
  }

  void add(const char* s) {
    if (!ok) return;
    while (*s) {
      if (len + 1 >= cap) { ok = false; return; }
      buf[len++] = *s++;
    }
    buf[len] = '\0';
  }

  // A number, or JSON null when the sensor has no value (or the value is NaN/inf).
  void number(bool valid, double v, const char* fmt) {
    if (!valid || isnan(v) || isinf(v)) { add("null"); return; }
    char tmp[24];
    const int n = snprintf(tmp, sizeof tmp, fmt, v);
    if (n < 0 || n >= (int)sizeof tmp) { ok = false; return; }
    add(tmp);
  }

  void unsignedNumber(unsigned long v) {
    char tmp[16];
    snprintf(tmp, sizeof tmp, "%lu", v);
    add(tmp);
  }

  void signedNumber(long v) {
    char tmp[16];
    snprintf(tmp, sizeof tmp, "%ld", v);
    add(tmp);
  }

  // A JSON string. Device ids and reset reasons are plain words, but escape anyway.
  void string(const char* s) {
    add("\"");
    for (; ok && *s; s++) {
      const unsigned char c = (unsigned char)*s;
      if (c == '"' || c == '\\') { const char esc[3] = {'\\', (char)c, '\0'}; add(esc); }
      else if (c < 0x20) add("?");
      else { const char one[2] = {(char)c, '\0'}; add(one); }
    }
    add("\"");
  }

  int result() const { return ok ? (int)len : -1; }
};

static void writeAlertList(Writer& w, uint8_t mask) {
  w.add("[");
  bool first = true;
  for (uint8_t bit = 0; bit < ALERT_COUNT; bit++) {
    if (!(mask & alertBitMask(bit))) continue;
    if (!first) w.add(",");
    w.string(alertName(bit));
    first = false;
  }
  w.add("]");
}

int formatAlertList(char* buf, size_t n, uint8_t mask) {
  Writer w(buf, n);
  writeAlertList(w, mask);
  return w.result();
}

int formatTelemetry(char* buf, size_t n, const Record& rec, const TelemetryMeta& meta) {
  const uint32_t ts = resolveTimestamp(rec, meta.nowTs, meta.nowUptimeS);
  // How long the reading waited before it was sent. Large = it sat in the offline queue.
  const uint32_t lateS = meta.nowUptimeS >= rec.uptimeS ? meta.nowUptimeS - rec.uptimeS : 0;

  Writer w(buf, n);
  w.add("{\"device_id\":");   w.string(meta.deviceId);
  w.add(",\"boot\":");        w.unsignedNumber(meta.boot);
  w.add(",\"seq\":");         w.unsignedNumber(rec.seq);
  w.add(",\"ts\":");          w.unsignedNumber(ts);
  w.add(",\"soil_moisture\":"); w.number(rec.soilOk, rec.soilRaw, "%.0f");
  w.add(",\"soil_pct\":");    w.number(rec.soilOk, soilRawToPercent(rec.soilRaw), "%.1f");
  w.add(",\"soil_temp_c\":"); w.number(rec.soilOk, rec.soilTempC, "%.1f");
  w.add(",\"air_temp_c\":");  w.number(rec.airOk, rec.airTempC, "%.1f");
  w.add(",\"humidity_pct\":"); w.number(rec.airOk, rec.humidity, "%.1f");
  w.add(",\"light_pct\":");   w.number(true, lightRawToPercent(rec.lightRaw), "%.0f");
  w.add(",\"light_fc\":");    w.number(true, lightRawToFootCandles(rec.lightRaw), "%.1f");
  w.add(",\"rssi_dbm\":");    w.signedNumber(rec.rssi);
  w.add(",\"uptime_s\":");    w.unsignedNumber(rec.uptimeS);
  w.add(",\"late_s\":");      w.unsignedNumber(lateS);
  w.add(",\"period_s\":");    w.unsignedNumber(meta.periodS);
  w.add(",\"reset\":");       w.string(meta.resetReason);
  w.add(",\"conn\":");        w.unsignedNumber(meta.mqttConnects);
  w.add(",\"dropped\":");     w.unsignedNumber(meta.dropped);
  w.add(",\"alerts\":");      writeAlertList(w, rec.alerts);
  w.add("}");
  return w.result();
}

int formatAlert(char* buf, size_t n, const char* deviceId, const char* type, bool active,
                float value, float threshold, uint32_t ts) {
  Writer w(buf, n);
  w.add("{\"device_id\":"); w.string(deviceId);
  w.add(",\"type\":");      w.string(type);
  w.add(",\"active\":");    w.add(active ? "true" : "false");
  w.add(",\"value\":");     w.number(true, value, "%.1f");
  w.add(",\"threshold\":"); w.number(true, threshold, "%.1f");
  w.add(",\"ts\":");        w.unsignedNumber(ts);
  w.add("}");
  return w.result();
}

// ---------------------------------------------------------------------------------------------
// Offline queue
// ---------------------------------------------------------------------------------------------

bool RecordQueue::push(const Record& rec) {
  bool kept = true;
  if (count_ == CAPACITY) {            // full: drop the oldest reading to make room
    head_ = (head_ + 1) % CAPACITY;
    count_--;
    dropped_++;
    kept = false;
  }
  items_[(head_ + count_) % CAPACITY] = rec;
  count_++;
  return kept;
}

bool RecordQueue::peek(Record& out) const {
  if (count_ == 0) return false;
  out = items_[head_];
  return true;
}

void RecordQueue::pop() {
  if (count_ == 0) return;
  head_ = (head_ + 1) % CAPACITY;
  count_--;
}

}  // namespace plant
