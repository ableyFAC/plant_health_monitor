This is a plant health monitor made for UCI's CS 147 IoT course.

The project uses an ESP32 with the Arduino framework alongside several components: an Adafruit STEMMA soil sensor, a SHT40 Temperature and Humidity Sensor, and a photoresistor.

## How it works

```
STEMMA soil sensor ─┐
SHT40 ──────────────┼─ ESP32 ──(Wi-Fi, TLS, MQTT, port 8883)──> EMQX Cloud ──> Node-RED dashboard
photoresistor ──────┘    │                                                        │
                    OLED, red LED, buzzer                          messages.jsonl (every message)
```

- Every 5 seconds the board reads the sensors, checks the alert limits and refreshes the OLED.
- Every 15 minutes it publishes one reading. The `FAST` serial command switches to 10 seconds for a demo.
- When a reading crosses a limit it publishes an alert right away. Dry soil also lights the red LED and beeps once.
- Readings go through a queue on the board. If Wi-Fi or the broker is down they wait there and are sent after it reconnects, with the time they were taken.
- A watchdog reboots the board if the main loop hangs for 90 seconds.

## Hardware

| Part | Quantity |
|---|---|
| ESP32 DevKit V1 | 1 |
| Adafruit STEMMA soil sensor (I2C, capacitive) | 1 |
| SHT40 temperature and humidity sensor | 1 |
| CdS photoresistor + 10 kΩ resistor | 1 |
| SSD1306 128x64 SPI OLED (from the kit, optional) | 1 |
| Red LED + 220 Ω resistor (from the kit, optional) | 1 |
| Passive buzzer (from the kit, optional) | 1 |

### Wiring

| Part | Pin on the part | ESP32 pin |
|---|---|---|
| Soil sensor | VIN | 3V3 |
| | GND | GND |
| | SDA | GPIO21 |
| | SCL | GPIO22 |
| SHT40 | VIN | 3V3 |
| | GND | GND |
| | SDA | GPIO21 |
| | SCL | GPIO22 |
| Photoresistor | one leg | 3V3 |
| | other leg | GPIO34, and through the 10 kΩ resistor to GND |
| OLED | SCK (D0) | GPIO18 |
| | MOSI (D1) | GPIO23 |
| | CS | GPIO5 |
| | DC | GPIO16 |
| | RES | GPIO17 |
| | VCC / GND | 3V3 / GND |
| Red LED | anode, through 220 Ω | GPIO2 |
| Buzzer | + | GPIO27 |

The soil sensor is at I2C address 0x36 and the SHT40 at 0x44. GPIO34 is used for the photoresistor because only the ADC1 pins work while Wi-Fi is on. The firmware runs without the OLED, LED and buzzer. If a sensor gives no reading its values are sent as `null` and its alerts keep the state they had. A sensor that did not answer at boot is tried again every minute.

Push the soil sensor into the soil until the whole pointed part is covered. The electronics at the top stay out of the soil.

## Build and upload

Install [PlatformIO](https://platformio.org/) (the VS Code extension or the command line), then:

```
pio run -t upload        # build and flash
pio device monitor       # serial monitor, 115200 baud
```

### First start: credentials

No password is in the source code. On the first start the board asks for five values in the serial monitor and stores them in its own flash (NVS):

1. Wi-Fi SSID (2.4 GHz, a normal password network. eduroam does not work)
2. Wi-Fi password
3. MQTT host (the EMQX deployment address)
4. MQTT username
5. MQTT password

They survive power cycles and new uploads.

### Serial commands

| Command | What it does |
|---|---|
| `HELP` | list the commands |
| `STATUS` | connection state, counters, boot number, last reset reason, queue size, active alerts |
| `PUB` | take a reading now |
| `FAST` | switch the publish period between 15 minutes and 10 seconds |
| `WIFI` | change only the Wi-Fi name and password, keep the MQTT settings |
| `PROVISION` | enter all five values again |
| `FORGET` | erase the stored values |

`PROVISION`, `WIFI` and `FORGET` can also be typed in the first 3 seconds after a reset. Type `FORGET` before the kit is returned.

## What the device sends

| Topic | Payload | Retained |
|---|---|---|
| `plant/plant-05/telemetry` | JSON reading, every period | no |
| `plant/plant-05/alert` | JSON, when a limit is crossed or cleared | no |
| `plant/plant-05/status` | `online` or `offline` (`offline` is the Last Will) | yes |

Telemetry:

```json
{"device_id":"plant-05","boot":7,"seq":96,"ts":1794571200,"soil_moisture":1100,"soil_pct":50.0,
 "soil_temp_c":21.8,"air_temp_c":22.4,"humidity_pct":48.1,"light_pct":50,"light_fc":1.7,
 "rssi_dbm":-61,"uptime_s":86220,"late_s":0,"period_s":900,"reset":"poweron","conn":2,
 "dropped":0,"alerts":["soil_dry","too_dark"]}
```

| Field | Meaning |
|---|---|
| `boot` | how many times the board has started. `seq` restarts at 1 on every boot, so `boot` + `seq` identify a reading |
| `seq` | reading counter. A missing number is a lost message |
| `ts` | Unix time (NTP) when the reading was taken, 0 if the clock was never set |
| `soil_moisture` / `soil_pct` | raw capacitance (about 200 dry, 2000 wet) and the same as a percentage |
| `light_pct` / `light_fc` | ADC reading as a percentage, and an estimate in foot candles |
| `late_s` | seconds between taking the reading and sending it. Large means it waited in the offline queue |
| `period_s` | the publish period when the message was sent |
| `reset` | why the board last restarted: `poweron`, `software`, `task_wdt`, `brownout`, `panic`... |
| `conn` | broker connections since boot. It goes up after every reconnect |
| `dropped` | readings thrown away because the offline queue (288 readings) was full |
| `alerts` | alerts active when the reading was taken |

Alert:

```json
{"device_id":"plant-05","type":"soil_dry","active":true,"value":18.2,"threshold":21.0,"ts":1794571800}
```

### Alert limits

Generic house-plant limits from the sources at the end of this file. They are in `lib/plant_logic/plant_logic.h` (`struct Thresholds`).

| Alert | Raised when | On the OLED |
|---|---|---|
| `soil_dry` / `soil_wet` | soil moisture at or below 21 % / at or above 40 % | WATER ME / TOO WET |
| `too_hot` / `too_cold` | air at or above 90 °F / at or below 50 °F | TOO HOT / TOO COLD |
| `air_dry` / `air_humid` | humidity at or below 60 % / at or above 70 % | AIR DRY / AIR HUMID |
| `too_dark` / `too_bright` | light at or below 500 fc / at or above 10000 fc | MORE LIGHT / LESS LIGHT |

An alert clears only after the reading comes back past the limit by a small margin (2 % soil, 2 % humidity, 1 °F, 10 % of the light limit), so a value sitting on the limit does not switch on and off.

## Dashboard (Node-RED)

Needs Node.js 18 or newer.

```
npm install -g --unsafe-perm node-red
cd ~/.node-red && npm install @flowfuse/node-red-dashboard
node-red
```

1. Open http://localhost:1880, menu > Import, choose `nodered/flows.json`.
2. Double-click an MQTT-in node and click the pencil next to "EMQX Cloud". Connection tab: your EMQX address, port 8883, Use TLS ticked. Security tab: username and password. Node-RED verifies the broker's certificate.
3. Deploy, then open http://localhost:1880/dashboard/plant

The page shows the connection state, the time of the last message, four gauges, four charts of the last 72 hours and a list of alerts and events. A red notification appears when the device goes offline, when an alert is raised, when no data has arrived for three periods, or when Node-RED itself loses its connection to the broker.

Node-RED keeps the broker password in `flows_cred.json` in `~/.node-red`, not in the flow. Do not commit that file.

### Message log

Every message is appended, with the time it arrived, to `~/plant-monitor-logs/messages.jsonl` (set the `PLANT_LOG_DIR` environment variable before starting Node-RED to use another folder). The flow also writes a heartbeat line every minute and a line whenever its own broker connection drops or returns, so the log shows when the receiver could not hear the device. After a restart the charts are rebuilt from this file.

## 72-hour reliability test

1. Put the device where it will stay, on USB power and a Wi-Fi network you control. Check `STATUS` shows Wi-Fi connected and MQTT `0 CONNECTED`.
2. Start Node-RED on a computer that stays awake for the whole run (on macOS: `caffeinate -i node-red`). Messages sent while the computer sleeps are gone: the device cannot know nobody was listening.
3. Note the start time. Leave everything alone for 72 hours.
4. Run the analysis:

```
python3 tools/analyze_log.py ~/plant-monitor-logs/messages.jsonl --start 2026-11-20T16:00 --end 2026-11-23T16:00
```

It prints the run length, device restarts and their reset reasons, how long the broker saw the device offline, messages expected and received, the sequence numbers that never arrived, and a table with every gap and what explains it: device restart, silence followed by a restart, lost connection with readings delivered late, messages lost in transit, the receiver not listening, or the device still silent at the end of the window.

Sequence numbers only show losses between messages that arrived. Readings that were still in the board's RAM queue when it restarted, or expected while it was off, show up as the difference between "expected by time" and "received".

## Tests

```
pio test -e native                                     # firmware logic, runs on the laptop
python3 -m unittest discover -s tools -p "test_*.py"   # log analysis
```

The firmware tests cover the unit conversions, every alert and its hysteresis, the JSON messages and the offline queue. They need a C++ compiler on the laptop (Xcode command line tools on macOS).

## Repository layout

| Path | Contents |
|---|---|
| `src/main.cpp` | sensors, alerts, publishing, serial commands |
| `src/plant.wifi.cpp` | Wi-Fi, MQTT over TLS, credentials in NVS, clock, boot counter |
| `lib/plant_logic/` | logic without hardware: conversions, limits, JSON, offline queue |
| `include/iot_*.h` | course helpers: pin map, OLED, serial input |
| `test/test_native/` | unit tests for `lib/plant_logic` |
| `nodered/flows.json` | dashboard and message log |
| `tools/analyze_log.py` | reliability numbers from the message log |

## Known limits

- The broker's certificate is not verified by the device (`setInsecure()`): the link is encrypted, but a fake access point could pretend to be the broker. Node-RED does verify it.
- Messages are not signed.
- Telemetry and alerts are QoS 0. A message handed to a connection that has just died is lost. For telemetry the sequence numbers make such a loss visible. An alert has no sequence number, but the `alerts` list in the next telemetry message still shows the state.
- The offline queue is in RAM. Readings still waiting in it are lost if the board restarts.
- Anyone with access to the USB port can use the serial commands.
- The limits are the same for every plant.
- The foot-candle value is an estimate from a photoresistor, not a calibrated light meter.

Sources that helped us create this monitor:
Plant tempearture: 
        https://www.americanmeadows.com/blogs/meadowscaping/how-hot-is-too-hot-for-plants
        https://extension.umn.edu/bringing-houseplants-in-for-winter

Humidity:
        https://www.polygongroup.com/en-US/blog/how-humidity-affects-the-growth-of-plants/
        https://plnts.com/en/care/doctor/temperature-and-humidity

Brightness:
    https://extension.umd.edu/resource/lighting-indoor-plants/
    https://modernsprout.com/blogs/gardening/how-much-light-do-indoor-plants-actually-need

Soil Moisture:
    https://www.acurite.com/blogs/acurite-in-your-home/soil-moisture-guide-for-plants-and-vegetables?srsltid=AYCX9vK1ywM4DdOQF6QsD1sTbhGVM4W1dulcQgKy-LG6f_vvEW7lI8jp
    
