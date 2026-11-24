// Unit tests for lib/plant_logic. They run on the laptop, no board needed:
//     pio test -e native

#include <string.h>
#include <unity.h>

#include "plant_logic.h"

using namespace plant;

void setUp() {}
void tearDown() {}

// A reading that is inside every limit, so no alert is active.
static Reading healthyReading() {
  Reading r;
  r.soilOk = true;
  r.airOk = true;
  r.soilPct = 30.0f;      // between 17 and 40
  r.airTempC = 22.0f;     // 71.6 F, between 50 and 90
  r.humidity = 50.0f;     // between 30 and 70
  r.lightFc = 10.0f;      // between 1 and 100 (estimated foot candles)
  return r;
}

static bool has(uint8_t mask, uint8_t bit) { return (mask & alertBitMask(bit)) != 0; }

// ------------------------------------------------------------------------------- conversions

void test_soil_percent_scales_between_dry_and_wet() {
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.0f, soilRawToPercent(200));
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 100.0f, soilRawToPercent(2000));
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 50.0f, soilRawToPercent(1100));
}

void test_soil_percent_is_clamped() {
  // Below the dry point must give 0, not a huge number from unsigned wrap-around.
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.0f, soilRawToPercent(0));
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.0f, soilRawToPercent(150));
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 100.0f, soilRawToPercent(3000));
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 100.0f, soilRawToPercent(65535));
}

void test_light_percent() {
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.0f, lightRawToPercent(0));
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 100.0f, lightRawToPercent(4095));
  TEST_ASSERT_FLOAT_WITHIN(0.1f, 50.0f, lightRawToPercent(2048));
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.0f, lightRawToPercent(-5));
}

void test_footcandles_edges_do_not_blow_up() {
  TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.0f, lightRawToFootCandles(0));
  TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.0f, lightRawToFootCandles(-1));
  TEST_ASSERT_FLOAT_WITHIN(0.001f, LIGHT_FC_MAX, lightRawToFootCandles(4095));
  TEST_ASSERT_TRUE(lightRawToFootCandles(4094) <= LIGHT_FC_MAX);
}

void test_footcandles_known_point() {
  // When the LDR equals its 10-lux resistance (15k) the result must be 10 lux = 0.929 fc.
  // vOut = 3.3 * 10k / (15k + 10k) = 1.32 V  ->  raw = 1.32 / 3.3 * 4096 = 1638.4
  TEST_ASSERT_FLOAT_WITHIN(0.02f, 10.0f / LUX_PER_FOOTCANDLE, lightRawToFootCandles(1638));
}

void test_footcandles_increase_with_light() {
  float last = -1.0f;
  for (int raw = 100; raw <= 4000; raw += 100) {
    const float fc = lightRawToFootCandles(raw);
    TEST_ASSERT_TRUE_MESSAGE(fc > last, "brighter reading must give more foot candles");
    last = fc;
  }
}

void test_celsius_to_fahrenheit() {
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 32.0f, cToF(0.0f));
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 212.0f, cToF(100.0f));
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 71.6f, cToF(22.0f));
}

// ------------------------------------------------------------------------------------ alerts

void test_healthy_reading_has_no_alerts() {
  TEST_ASSERT_EQUAL_UINT8(0, evaluateAlerts(healthyReading(), Thresholds(), 0));
  TEST_ASSERT_EQUAL_STRING("OK", statusText(0));
}

void test_room_temperature_is_not_too_cold() {
  // The bug this replaces compared Celsius against Fahrenheit limits, so 22 C counted as
  // "below 50" and the device always said too cold.
  Reading r = healthyReading();
  r.airTempC = 22.0f;
  const uint8_t mask = evaluateAlerts(r, Thresholds(), 0);
  TEST_ASSERT_FALSE(has(mask, ALERT_TOO_COLD));
  TEST_ASSERT_FALSE(has(mask, ALERT_TOO_HOT));
}

void test_temperature_limits_are_fahrenheit() {
  Reading r = healthyReading();
  r.airTempC = 33.0f;   // 91.4 F
  TEST_ASSERT_TRUE(has(evaluateAlerts(r, Thresholds(), 0), ALERT_TOO_HOT));
  r.airTempC = 31.0f;   // 87.8 F
  TEST_ASSERT_FALSE(has(evaluateAlerts(r, Thresholds(), 0), ALERT_TOO_HOT));
  r.airTempC = 9.0f;    // 48.2 F
  TEST_ASSERT_TRUE(has(evaluateAlerts(r, Thresholds(), 0), ALERT_TOO_COLD));
  r.airTempC = 11.0f;   // 51.8 F
  TEST_ASSERT_FALSE(has(evaluateAlerts(r, Thresholds(), 0), ALERT_TOO_COLD));
}

void test_each_alert_fires_on_its_own() {
  const Thresholds t;
  Reading r;

  r = healthyReading(); r.soilPct = 10.0f;
  TEST_ASSERT_EQUAL_UINT8(alertBitMask(ALERT_SOIL_DRY), evaluateAlerts(r, t, 0));
  r = healthyReading(); r.soilPct = 60.0f;
  TEST_ASSERT_EQUAL_UINT8(alertBitMask(ALERT_SOIL_WET), evaluateAlerts(r, t, 0));
  r = healthyReading(); r.humidity = 20.0f;
  TEST_ASSERT_EQUAL_UINT8(alertBitMask(ALERT_AIR_DRY), evaluateAlerts(r, t, 0));
  r = healthyReading(); r.humidity = 85.0f;
  TEST_ASSERT_EQUAL_UINT8(alertBitMask(ALERT_AIR_HUMID), evaluateAlerts(r, t, 0));
  r = healthyReading(); r.lightFc = 0.5f;
  TEST_ASSERT_EQUAL_UINT8(alertBitMask(ALERT_TOO_DARK), evaluateAlerts(r, t, 0));
  r = healthyReading(); r.lightFc = 500.0f;
  TEST_ASSERT_EQUAL_UINT8(alertBitMask(ALERT_TOO_BRIGHT), evaluateAlerts(r, t, 0));
}

void test_limit_itself_counts_as_alert() {
  Reading r = healthyReading();
  r.soilPct = 17.0f;
  TEST_ASSERT_TRUE(has(evaluateAlerts(r, Thresholds(), 0), ALERT_SOIL_DRY));
  r.soilPct = 17.1f;
  TEST_ASSERT_FALSE(has(evaluateAlerts(r, Thresholds(), 0), ALERT_SOIL_DRY));
}

void test_hysteresis_stops_flapping() {
  const Thresholds t;                       // soil dry at 17 %, margin 2 %
  Reading r = healthyReading();
  uint8_t mask = 0;

  r.soilPct = 16.0f; mask = evaluateAlerts(r, t, mask);
  TEST_ASSERT_TRUE(has(mask, ALERT_SOIL_DRY));     // crossed the limit: on
  r.soilPct = 18.0f; mask = evaluateAlerts(r, t, mask);
  TEST_ASSERT_TRUE(has(mask, ALERT_SOIL_DRY));     // back above 17 but inside the margin: still on
  r.soilPct = 19.5f; mask = evaluateAlerts(r, t, mask);
  TEST_ASSERT_FALSE(has(mask, ALERT_SOIL_DRY));    // above 17 + 2: off
  r.soilPct = 18.0f; mask = evaluateAlerts(r, t, mask);
  TEST_ASSERT_FALSE(has(mask, ALERT_SOIL_DRY));    // inside the margin again, but it was off: stays off
}

void test_hysteresis_on_upper_limit() {
  const Thresholds t;                       // too humid at 70 %, margin 2 %
  Reading r = healthyReading();
  uint8_t mask = 0;
  r.humidity = 71.0f; mask = evaluateAlerts(r, t, mask);
  TEST_ASSERT_TRUE(has(mask, ALERT_AIR_HUMID));
  r.humidity = 69.0f; mask = evaluateAlerts(r, t, mask);
  TEST_ASSERT_TRUE(has(mask, ALERT_AIR_HUMID));
  r.humidity = 67.5f; mask = evaluateAlerts(r, t, mask);
  TEST_ASSERT_FALSE(has(mask, ALERT_AIR_HUMID));
}

void test_humidity_and_light_limits_count_as_alert() {
  const Thresholds t;
  Reading r = healthyReading();
  r.humidity = t.humidLow;                  // exactly 30 %
  TEST_ASSERT_TRUE(has(evaluateAlerts(r, t, 0), ALERT_AIR_DRY));
  r.humidity = t.humidLow + 0.1f;
  TEST_ASSERT_FALSE(has(evaluateAlerts(r, t, 0), ALERT_AIR_DRY));

  r = healthyReading();
  r.lightFc = t.darkFc;                     // exactly 1 fc
  TEST_ASSERT_TRUE(has(evaluateAlerts(r, t, 0), ALERT_TOO_DARK));
  r.lightFc = t.darkFc + 0.01f;
  TEST_ASSERT_FALSE(has(evaluateAlerts(r, t, 0), ALERT_TOO_DARK));
  r.lightFc = t.brightFc;                   // exactly 100 fc
  TEST_ASSERT_TRUE(has(evaluateAlerts(r, t, 0), ALERT_TOO_BRIGHT));
  r.lightFc = t.brightFc - 0.1f;
  TEST_ASSERT_FALSE(has(evaluateAlerts(r, t, 0), ALERT_TOO_BRIGHT));
}

void test_light_hysteresis_is_a_fraction_of_the_limit() {
  const Thresholds t;
  Reading r = healthyReading();
  uint8_t mask = 0;

  r.lightFc = t.darkFc * 0.5f; mask = evaluateAlerts(r, t, mask);
  TEST_ASSERT_TRUE(has(mask, ALERT_TOO_DARK));
  r.lightFc = t.darkFc * (1.0f + t.lightHystFrac * 0.5f); mask = evaluateAlerts(r, t, mask);
  TEST_ASSERT_TRUE(has(mask, ALERT_TOO_DARK));      // above the limit but inside the margin
  r.lightFc = t.darkFc * (1.0f + t.lightHystFrac * 2.0f); mask = evaluateAlerts(r, t, mask);
  TEST_ASSERT_FALSE(has(mask, ALERT_TOO_DARK));     // past the margin

  r.lightFc = t.brightFc * 2.0f; mask = evaluateAlerts(r, t, mask);
  TEST_ASSERT_TRUE(has(mask, ALERT_TOO_BRIGHT));
  r.lightFc = t.brightFc * (1.0f - t.lightHystFrac * 0.5f); mask = evaluateAlerts(r, t, mask);
  TEST_ASSERT_TRUE(has(mask, ALERT_TOO_BRIGHT));
  r.lightFc = t.brightFc * (1.0f - t.lightHystFrac * 2.0f); mask = evaluateAlerts(r, t, mask);
  TEST_ASSERT_FALSE(has(mask, ALERT_TOO_BRIGHT));
}

void test_measured_adc_readings_give_the_expected_light_state() {
  // The light limits are in the photoresistor's own units, so tie them to the raw ADC values
  // measured on 2026-11-23. If the divider constants change, this fails instead of the alerts
  // silently moving.
  const Thresholds t;
  Reading r = healthyReading();
  r.lightFc = lightRawToFootCandles(2435);          // lit room
  TEST_ASSERT_EQUAL_UINT8(0, evaluateAlerts(r, t, 0));
  r.lightFc = lightRawToFootCandles(1390);          // sensor covered by a hand
  TEST_ASSERT_EQUAL_UINT8(alertBitMask(ALERT_TOO_DARK), evaluateAlerts(r, t, 0));
  r.lightFc = lightRawToFootCandles(4095);          // phone flashlight: ADC full scale
  TEST_ASSERT_EQUAL_UINT8(alertBitMask(ALERT_TOO_BRIGHT), evaluateAlerts(r, t, 0));
}

void test_missing_sensor_raises_nothing() {
  Reading r = healthyReading();
  r.soilOk = false; r.soilPct = 0.0f;       // would be "dry" if it were trusted
  r.airOk = false;  r.airTempC = -40.0f; r.humidity = 0.0f;
  const uint8_t mask = evaluateAlerts(r, Thresholds(), 0);
  TEST_ASSERT_EQUAL_UINT8(0, mask);
}

void test_failed_read_keeps_the_alert_state() {
  // One failed I2C read must not clear an active alert (and re-raise it 5 s later).
  Reading r = healthyReading();
  r.soilPct = 5.0f;
  r.humidity = 20.0f;
  uint8_t mask = evaluateAlerts(r, Thresholds(), 0);
  TEST_ASSERT_TRUE(has(mask, ALERT_SOIL_DRY));
  TEST_ASSERT_TRUE(has(mask, ALERT_AIR_DRY));

  r.soilOk = false; r.soilPct = 0.0f;
  r.airOk = false;  r.humidity = 0.0f; r.airTempC = 0.0f;
  mask = evaluateAlerts(r, Thresholds(), mask);
  TEST_ASSERT_TRUE(has(mask, ALERT_SOIL_DRY));
  TEST_ASSERT_TRUE(has(mask, ALERT_AIR_DRY));
  TEST_ASSERT_FALSE(has(mask, ALERT_TOO_COLD));     // 0 C is not a real reading: nothing new raised
  TEST_ASSERT_FALSE(has(mask, ALERT_SOIL_WET));
}

void test_failed_read_keeps_the_hysteresis() {
  Reading r = healthyReading();
  uint8_t mask = 0;
  r.soilPct = 16.0f; mask = evaluateAlerts(r, Thresholds(), mask);    // dry: on
  r.soilPct = 18.0f; mask = evaluateAlerts(r, Thresholds(), mask);    // inside the margin: still on
  r.soilOk = false;  mask = evaluateAlerts(r, Thresholds(), mask);    // failed read
  r.soilOk = true;   mask = evaluateAlerts(r, Thresholds(), mask);    // 18 % again
  TEST_ASSERT_TRUE(has(mask, ALERT_SOIL_DRY));                        // must not have dropped out
}

void test_alert_value_is_null_without_a_reading() {
  Reading r = healthyReading();
  r.soilOk = false;
  r.airOk = false;
  TEST_ASSERT_TRUE(alertValue(ALERT_SOIL_DRY, r) != alertValue(ALERT_SOIL_DRY, r));   // NaN
  TEST_ASSERT_TRUE(alertValue(ALERT_TOO_HOT, r) != alertValue(ALERT_TOO_HOT, r));
  TEST_ASSERT_TRUE(alertValue(ALERT_AIR_DRY, r) != alertValue(ALERT_AIR_DRY, r));
  char buf[200];
  TEST_ASSERT_TRUE(formatAlert(buf, sizeof buf, "plant-05", "soil_dry", true,
                               alertValue(ALERT_SOIL_DRY, r), 21.0f, 0u) > 0);
  TEST_ASSERT_NOT_NULL(strstr(buf, "\"value\":null"));
}

void test_status_text_uses_priority_order() {
  TEST_ASSERT_EQUAL_STRING("WATER ME", statusText(alertBitMask(ALERT_SOIL_DRY) | alertBitMask(ALERT_TOO_DARK)));
  TEST_ASSERT_EQUAL_STRING("TOO HOT", statusText(alertBitMask(ALERT_TOO_HOT) | alertBitMask(ALERT_AIR_DRY)));
  TEST_ASSERT_EQUAL_STRING("MORE LIGHT", statusText(alertBitMask(ALERT_TOO_DARK)));
}

void test_alert_names_values_and_thresholds() {
  const Thresholds t;
  Reading r = healthyReading();
  r.soilPct = 12.5f; r.airTempC = 35.0f; r.humidity = 44.0f; r.lightFc = 3.0f;

  TEST_ASSERT_EQUAL_STRING("soil_dry", alertName(ALERT_SOIL_DRY));
  TEST_ASSERT_EQUAL_STRING("too_bright", alertName(ALERT_TOO_BRIGHT));
  TEST_ASSERT_EQUAL_STRING("unknown", alertName(ALERT_COUNT));

  TEST_ASSERT_FLOAT_WITHIN(0.01f, 12.5f, alertValue(ALERT_SOIL_DRY, r));
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 95.0f, alertValue(ALERT_TOO_HOT, r));   // reported in Fahrenheit
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 44.0f, alertValue(ALERT_AIR_DRY, r));
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 3.0f, alertValue(ALERT_TOO_DARK, r));

  TEST_ASSERT_FLOAT_WITHIN(0.01f, 17.0f, alertThreshold(ALERT_SOIL_DRY, t));
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 40.0f, alertThreshold(ALERT_SOIL_WET, t));
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 90.0f, alertThreshold(ALERT_TOO_HOT, t));
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 50.0f, alertThreshold(ALERT_TOO_COLD, t));
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 30.0f, alertThreshold(ALERT_AIR_DRY, t));
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 70.0f, alertThreshold(ALERT_AIR_HUMID, t));
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 1.0f, alertThreshold(ALERT_TOO_DARK, t));
  TEST_ASSERT_FLOAT_WITHIN(0.01f, 100.0f, alertThreshold(ALERT_TOO_BRIGHT, t));
}

// --------------------------------------------------------------------------------- telemetry

static Record sampleRecord() {
  Record rec;
  rec.seq = 96;
  rec.ts = 1794571200;
  rec.uptimeS = 86220;
  rec.soilRaw = 1100;
  rec.lightRaw = 2048;
  rec.soilTempC = 21.84f;
  rec.airTempC = 22.44f;
  rec.humidity = 48.06f;
  rec.rssi = -61;
  rec.alerts = alertBitMask(ALERT_SOIL_DRY) | alertBitMask(ALERT_TOO_DARK);
  rec.soilOk = true;
  rec.airOk = true;
  return rec;
}

static TelemetryMeta sampleMeta() {
  TelemetryMeta m;
  m.deviceId = "plant-05";
  m.resetReason = "poweron";
  m.boot = 7;
  m.periodS = 900;
  m.nowTs = 1794571200;
  m.nowUptimeS = 86220;
  m.mqttConnects = 2;
  m.dropped = 0;
  return m;
}

void test_telemetry_json_exact() {
  char buf[512];
  const int n = formatTelemetry(buf, sizeof buf, sampleRecord(), sampleMeta());
  TEST_ASSERT_TRUE(n > 0);
  TEST_ASSERT_EQUAL_INT((int)strlen(buf), n);
  TEST_ASSERT_EQUAL_STRING(
      "{\"device_id\":\"plant-05\",\"boot\":7,\"seq\":96,\"ts\":1794571200,"
      "\"soil_moisture\":1100,\"soil_pct\":50.0,\"soil_temp_c\":21.8,\"air_temp_c\":22.4,"
      "\"humidity_pct\":48.1,\"light_pct\":50,\"light_fc\":1.7,\"rssi_dbm\":-61,"
      "\"uptime_s\":86220,\"late_s\":0,\"period_s\":900,\"reset\":\"poweron\",\"conn\":2,"
      "\"dropped\":0,\"alerts\":[\"soil_dry\",\"too_dark\"]}",
      buf);
}

void test_telemetry_missing_sensors_are_null() {
  Record rec = sampleRecord();
  rec.soilOk = false;
  rec.airOk = false;
  rec.alerts = 0;
  char buf[512];
  TEST_ASSERT_TRUE(formatTelemetry(buf, sizeof buf, rec, sampleMeta()) > 0);
  TEST_ASSERT_NOT_NULL(strstr(buf, "\"soil_moisture\":null"));
  TEST_ASSERT_NOT_NULL(strstr(buf, "\"soil_pct\":null"));
  TEST_ASSERT_NOT_NULL(strstr(buf, "\"soil_temp_c\":null"));
  TEST_ASSERT_NOT_NULL(strstr(buf, "\"air_temp_c\":null"));
  TEST_ASSERT_NOT_NULL(strstr(buf, "\"humidity_pct\":null"));
  TEST_ASSERT_NOT_NULL(strstr(buf, "\"alerts\":[]"));
}

void test_telemetry_reports_how_late_it_is() {
  Record rec = sampleRecord();          // taken at uptime 86220
  TelemetryMeta m = sampleMeta();
  m.nowUptimeS = 86220 + 3600;          // sent an hour later, after an outage
  m.nowTs = rec.ts + 3600;
  char buf[512];
  TEST_ASSERT_TRUE(formatTelemetry(buf, sizeof buf, rec, m) > 0);
  TEST_ASSERT_NOT_NULL(strstr(buf, "\"late_s\":3600"));
  TEST_ASSERT_NOT_NULL(strstr(buf, "\"ts\":1794571200"));   // still the time it was taken
}

void test_telemetry_fits_the_firmware_buffer_in_the_worst_case() {
  // Biggest possible message: every number at its widest and all eight alerts at once.
  Record rec;
  rec.seq = 4294967295u; rec.ts = 4294967295u; rec.uptimeS = 4294967295u;
  rec.soilRaw = 65535; rec.lightRaw = 4095;
  rec.soilTempC = -123.4f; rec.airTempC = -123.4f; rec.humidity = 100.0f;
  rec.rssi = -128; rec.alerts = 0xFF; rec.soilOk = true; rec.airOk = true;
  TelemetryMeta m;
  m.deviceId = "plant-05"; m.resetReason = "deepsleep";
  m.boot = 4294967295u; m.periodS = 4294967295u; m.nowTs = 4294967295u; m.nowUptimeS = 4294967295u;
  m.mqttConnects = 4294967295u; m.dropped = 4294967295u;
  char buf[480];                         // same size as the buffer in main.cpp
  const int n = formatTelemetry(buf, sizeof buf, rec, m);
  TEST_ASSERT_TRUE_MESSAGE(n > 0, "worst-case telemetry must fit in 480 bytes");
}

void test_telemetry_too_small_buffer_returns_error() {
  char buf[40];
  TEST_ASSERT_EQUAL_INT(-1, formatTelemetry(buf, sizeof buf, sampleRecord(), sampleMeta()));
  TEST_ASSERT_EQUAL_INT(-1, formatTelemetry(buf, 0, sampleRecord(), sampleMeta()));
}

void test_strings_are_escaped() {
  TelemetryMeta m = sampleMeta();
  m.deviceId = "pl\"ant\\5";
  char buf[512];
  TEST_ASSERT_TRUE(formatTelemetry(buf, sizeof buf, sampleRecord(), m) > 0);
  TEST_ASSERT_NOT_NULL(strstr(buf, "\"device_id\":\"pl\\\"ant\\\\5\""));
}

void test_timestamp_is_backfilled_from_uptime() {
  Record rec;
  rec.ts = 0;                 // taken before the clock was set
  rec.uptimeS = 100;
  // Clock is set now: it is 1,000,000 and the board has been up 160 s, so the reading is 60 s old.
  TEST_ASSERT_EQUAL_UINT32(999940u, resolveTimestamp(rec, 1000000u, 160u));
  // Clock still not set: nothing to work with.
  TEST_ASSERT_EQUAL_UINT32(0u, resolveTimestamp(rec, 0u, 160u));
  // A reading that already has a time keeps it.
  rec.ts = 555u;
  TEST_ASSERT_EQUAL_UINT32(555u, resolveTimestamp(rec, 1000000u, 160u));
}

void test_alert_json() {
  char buf[200];
  const int n = formatAlert(buf, sizeof buf, "plant-05", "soil_dry", true, 12.34f, 21.0f, 1794571800u);
  TEST_ASSERT_TRUE(n > 0);
  TEST_ASSERT_EQUAL_STRING(
      "{\"device_id\":\"plant-05\",\"type\":\"soil_dry\",\"active\":true,\"value\":12.3,"
      "\"threshold\":21.0,\"ts\":1794571800}",
      buf);
  TEST_ASSERT_TRUE(formatAlert(buf, sizeof buf, "plant-05", "soil_dry", false, 30.0f, 21.0f, 0u) > 0);
  TEST_ASSERT_NOT_NULL(strstr(buf, "\"active\":false"));
  TEST_ASSERT_EQUAL_INT(-1, formatAlert(buf, 10, "plant-05", "soil_dry", true, 1.0f, 2.0f, 3u));
}

void test_alert_list() {
  char buf[128];
  TEST_ASSERT_TRUE(formatAlertList(buf, sizeof buf, 0) > 0);
  TEST_ASSERT_EQUAL_STRING("[]", buf);
  TEST_ASSERT_TRUE(formatAlertList(buf, sizeof buf, alertBitMask(ALERT_TOO_HOT)) > 0);
  TEST_ASSERT_EQUAL_STRING("[\"too_hot\"]", buf);
}

// ------------------------------------------------------------------------------------- queue

// The queue is about 10 KB, so keep it off the test's stack.
static RecordQueue queue;

static Record withSeq(uint32_t seq) {
  Record r;
  r.seq = seq;
  return r;
}

void test_queue_is_first_in_first_out() {
  queue = RecordQueue();
  TEST_ASSERT_TRUE(queue.empty());
  Record out;
  TEST_ASSERT_FALSE(queue.peek(out));

  TEST_ASSERT_TRUE(queue.push(withSeq(1)));
  TEST_ASSERT_TRUE(queue.push(withSeq(2)));
  TEST_ASSERT_TRUE(queue.push(withSeq(3)));
  TEST_ASSERT_EQUAL_UINT32(3, queue.size());

  TEST_ASSERT_TRUE(queue.peek(out)); TEST_ASSERT_EQUAL_UINT32(1, out.seq);
  TEST_ASSERT_TRUE(queue.peek(out)); TEST_ASSERT_EQUAL_UINT32(1, out.seq);   // peek does not remove
  queue.pop();
  TEST_ASSERT_TRUE(queue.peek(out)); TEST_ASSERT_EQUAL_UINT32(2, out.seq);
  queue.pop();
  queue.pop();
  TEST_ASSERT_TRUE(queue.empty());
  queue.pop();                                                              // pop on empty is harmless
  TEST_ASSERT_TRUE(queue.empty());
}

void test_queue_drops_oldest_when_full() {
  queue = RecordQueue();
  for (uint32_t i = 1; i <= RecordQueue::CAPACITY; i++) TEST_ASSERT_TRUE(queue.push(withSeq(i)));
  TEST_ASSERT_EQUAL_UINT32(RecordQueue::CAPACITY, queue.size());
  TEST_ASSERT_EQUAL_UINT32(0, queue.dropped());

  TEST_ASSERT_FALSE(queue.push(withSeq(RecordQueue::CAPACITY + 1)));        // full: oldest goes
  TEST_ASSERT_FALSE(queue.push(withSeq(RecordQueue::CAPACITY + 2)));
  TEST_ASSERT_EQUAL_UINT32(RecordQueue::CAPACITY, queue.size());
  TEST_ASSERT_EQUAL_UINT32(2, queue.dropped());

  Record out;
  TEST_ASSERT_TRUE(queue.peek(out));
  TEST_ASSERT_EQUAL_UINT32(3, out.seq);                                     // 1 and 2 were dropped
}

void test_queue_keeps_order_across_wrap_around() {
  queue = RecordQueue();
  uint32_t next = 1, expect = 1;
  Record out;
  // Push 5 and pop 3 over and over so the indexes wrap around the array many times.
  for (int round = 0; round < 400; round++) {
    for (int i = 0; i < 5; i++) queue.push(withSeq(next++));
    for (int i = 0; i < 3; i++) {
      if (queue.peek(out)) {
        if (out.seq > expect) expect = out.seq;      // some were dropped once it filled up
        TEST_ASSERT_EQUAL_UINT32(expect, out.seq);
        expect++;
        queue.pop();
      }
    }
  }
  // Whatever is left must still come out in increasing order with no holes.
  while (queue.peek(out)) {
    TEST_ASSERT_EQUAL_UINT32(expect, out.seq);
    expect++;
    queue.pop();
  }
  TEST_ASSERT_EQUAL_UINT32(next, expect);
}

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_soil_percent_scales_between_dry_and_wet);
  RUN_TEST(test_soil_percent_is_clamped);
  RUN_TEST(test_light_percent);
  RUN_TEST(test_footcandles_edges_do_not_blow_up);
  RUN_TEST(test_footcandles_known_point);
  RUN_TEST(test_footcandles_increase_with_light);
  RUN_TEST(test_celsius_to_fahrenheit);
  RUN_TEST(test_healthy_reading_has_no_alerts);
  RUN_TEST(test_room_temperature_is_not_too_cold);
  RUN_TEST(test_temperature_limits_are_fahrenheit);
  RUN_TEST(test_each_alert_fires_on_its_own);
  RUN_TEST(test_limit_itself_counts_as_alert);
  RUN_TEST(test_hysteresis_stops_flapping);
  RUN_TEST(test_hysteresis_on_upper_limit);
  RUN_TEST(test_humidity_and_light_limits_count_as_alert);
  RUN_TEST(test_light_hysteresis_is_a_fraction_of_the_limit);
  RUN_TEST(test_measured_adc_readings_give_the_expected_light_state);
  RUN_TEST(test_missing_sensor_raises_nothing);
  RUN_TEST(test_failed_read_keeps_the_alert_state);
  RUN_TEST(test_failed_read_keeps_the_hysteresis);
  RUN_TEST(test_alert_value_is_null_without_a_reading);
  RUN_TEST(test_status_text_uses_priority_order);
  RUN_TEST(test_alert_names_values_and_thresholds);
  RUN_TEST(test_telemetry_json_exact);
  RUN_TEST(test_telemetry_missing_sensors_are_null);
  RUN_TEST(test_telemetry_reports_how_late_it_is);
  RUN_TEST(test_telemetry_fits_the_firmware_buffer_in_the_worst_case);
  RUN_TEST(test_telemetry_too_small_buffer_returns_error);
  RUN_TEST(test_strings_are_escaped);
  RUN_TEST(test_timestamp_is_backfilled_from_uptime);
  RUN_TEST(test_alert_json);
  RUN_TEST(test_alert_list);
  RUN_TEST(test_queue_is_first_in_first_out);
  RUN_TEST(test_queue_drops_oldest_when_full);
  RUN_TEST(test_queue_keeps_order_across_wrap_around);
  return UNITY_END();
}
