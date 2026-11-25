This is a plant health monitor made for UCI's CS 147 IoT course.

The project uses an ESP32 with the Arduino framework alongside several components: an Adafruit STEMMA soil sensor, a SHT40 Temperature and Humidity Sensor, and a photoresistor.

## How it works

```
STEMMA soil sensor ─┐
SHT40 ──────────────┼─ ESP32 ──(Wi-Fi, TLS, MQTT, port 8883)──> EMQX Cloud ──> Node-RED dashboard
photoresistor ──────┘    │                                                        │
                 on-board LED (OLED, red LED,                      messages.jsonl (every message)
                 buzzer are optional)                              phone notification
```

- Every 5 seconds the board reads the sensors and checks the alert limits (and refreshes the OLED if one is connected). Every 15 seconds it prints the readings on the serial monitor.
- Every 15 minutes it publishes one reading. The `FAST` serial command switches to 10 seconds for a demo.
- When a reading crosses a limit it publishes an alert right away. Dry soil also lights the blue LED on the ESP32 board (GPIO2). If a red LED and a buzzer from the kit are wired, the LED lights too and the buzzer beeps once.
- Readings go through a queue on the board. If Wi-Fi or the broker is down they wait there and are sent after it reconnects, with the time they were taken.
- A watchdog reboots the board if the main loop hangs for 90 seconds.

## Quick start

The sections below have the details. This is the order to do them in.

1. Wire the sensors ([Hardware](#hardware)).
2. Create the broker and its two users ([Broker](#broker-emqx-cloud)).
3. Flash the board and type the five settings into the serial monitor ([Build and upload](#build-and-upload)).
4. Install Node-RED, import the flow, fill in the broker, deploy ([Dashboard](#dashboard-node-red)).
5. Lock the Node-RED editor, and set up the phone notification if you want it.
6. Check it works: type `STATUS` and look for `MQTT : 0 CONNECTED`, then open the dashboard and wait for the first reading. Pull the soil sensor out of the soil: within a few seconds the blue LED on the board lights, the serial monitor prints `ALERT soil_dry raised` and the dashboard shows an alert.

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

Wire the soil sensor by the pin names printed next to its connector, not by wire colour: on our cable the colours are in the opposite order from the usual one (red is SDA, black is SCL, white is VIN, yellow is GND). Swapping VIN and GND can damage the sensor.

The soil sensor is at I2C address 0x36 and the SHT40 at 0x44. GPIO34 is used for the photoresistor because only the ADC1 pins work while Wi-Fi is on. The firmware runs without the OLED, LED and buzzer. If a sensor gives no reading its values are sent as `null` and its alerts keep the state they had. A sensor that did not answer at boot is tried again every minute.

Push the soil sensor into the soil until the whole pointed part is covered. The electronics at the top stay out of the soil.

## Broker (EMQX Cloud)

The free Serverless plan is enough. The board uses MQTT over TLS on port 8883.

1. Create a Serverless deployment at https://cloud.emqx.com and note its address (`xxxx.emqxsl.com`).
2. In the deployment, open Access Control > Authentication and add two users with long random passwords: one for the board (for example `plant-05-device`) and one for the dashboard (for example `plant-05-dashboard`).
3. Open the Client Authorization page and add three rules:

| Tab | Username | Topic | Action | Permission |
|---|---|---|---|---|
| Username | the board's user | `plant/plant-05/#` | Publish | Allow |
| Username | the dashboard's user | `plant/plant-05/#` | Subscribe | Allow |
| All Users | | `#` | Publish and Subscribe | Deny |

A Serverless deployment allows everything that no rule denies, so the last rule is the one that makes the first two matter. Rules for a username are checked before the rules for all users. With these three, the board can only publish to its own topics, the dashboard can only read them, and a password read out of the board's flash cannot be used to subscribe or to publish anywhere else.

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
4. MQTT username (the board's user from the broker section)
5. MQTT password

They survive power cycles and new uploads. After that the firmware does not print the Wi-Fi name, the broker address or the username again, because anyone can open the serial monitor. One exception is outside our code: if the broker's name cannot be resolved, the ESP32 library prints an error line that contains the address.

The board only connects to a broker whose certificate chains to DigiCert Global Root G2, the root EMQX Cloud uses (`include/broker_ca.h`). With another broker, put that broker's root CA in this file. If the certificate does not match, the serial monitor shows `X509 - Certificate verification failed` and `MQTT: failed, -2 CONNECT_FAILED`.

### Serial commands

| Command | What it does |
|---|---|
| `HELP` | list the commands |
| `STATUS` | connection state, counters, boot number, last reset reason, queue size, active alerts. No account details |
| `PUB` | take a reading now |
| `FAST` | switch the publish period between 15 minutes and 10 seconds |
| `WIFI` | change only the Wi-Fi name and password, keep the MQTT settings |
| `PROVISION` | enter all five values again |
| `FORGET` | erase the stored values. It asks first: type `YES` to erase, `NO` to cancel. No answer in 30 seconds also cancels |

`PROVISION`, `WIFI` and `FORGET` can also be typed in the first 3 seconds after a reset.

The serial monitor sends a line when you press Enter. Characters typed earlier without Enter are still in that line, so if a command answers `ERR unknown command`, press Enter once and type it again.

Before the board is handed to someone else or the kit is returned, erase the whole settings partition from the laptop. `FORGET` is not enough for that: it marks the entries as deleted, but the old values can still be read out of the flash with a USB cable.

```
pio pkg exec -p tool-esptoolpy -- esptool.py --port <port> erase_region 0x9000 0x5000
```

This also resets the boot counter.

## What the device sends

| Topic | Payload | Retained |
|---|---|---|
| `plant/plant-05/telemetry` | JSON reading, every period | no |
| `plant/plant-05/alert` | JSON, when a limit is crossed or cleared | no |
| `plant/plant-05/status` | `online` or `offline` (`offline` is the Last Will) | yes |

Telemetry:

```json
{"device_id":"plant-05","boot":7,"seq":96,"ts":1794571200,"soil_moisture":470,"soil_pct":15.0,
 "soil_temp_c":21.8,"air_temp_c":22.4,"humidity_pct":48.1,"light_pct":50,"light_fc":1.7,
 "rssi_dbm":-61,"uptime_s":86220,"late_s":0,"period_s":900,"reset":"poweron","conn":2,
 "dropped":0,"alerts":["soil_dry"]}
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
{"device_id":"plant-05","type":"soil_dry","active":true,"value":15.0,"threshold":17.0,"ts":1794571800}
```

### Alert limits

They are in `lib/plant_logic/plant_logic.h` (`struct Thresholds`). Temperature follows the sources at the end of this file. Soil, humidity and light were set from what the device measured on 2026-11-23: with the first values (dry soil at 21 %, dry air at 60 %, too dark at 500 fc) those alerts were on all the time with a watered plant in a normal room.

| Alert | Raised when | Status line (serial monitor, OLED) |
|---|---|---|
| `soil_dry` / `soil_wet` | soil moisture at or below 17 % / at or above 40 % | WATER ME / TOO WET |
| `too_hot` / `too_cold` | air at or above 90 °F / at or below 50 °F | TOO HOT / TOO COLD |
| `air_dry` / `air_humid` | humidity at or below 30 % / at or above 70 % | AIR DRY / AIR HUMID |
| `too_dark` / `too_bright` | light at or below 1 fc / at or above 100 fc (sensor estimate, see below) | MORE LIGHT / LESS LIGHT |

An alert clears only after the reading comes back past the limit by a small margin (2 % soil, 2 % humidity, 1 °F, 10 % of the light limit), so a value sitting on the limit does not switch on and off.

Measurements behind the limits:

| What | Reading |
|---|---|
| Dry soil, plant needs water | 15 % |
| Same soil right after watering | 27 % |
| Same soil once the water has settled | about 20 % |
| Sensor in the air | 7 % |
| Room air | 49 to 52 % RH |
| Light, lit room | 2.9 to 3.7 fc |
| Light, sensor covered by a hand | 0.6 fc |
| Light, phone flashlight on the sensor | ADC full scale |

The foot-candle value is an estimate from a photoresistor and reads far lower than a real light meter, so the light limits are in the sensor's own units. A dark room at night raises `too_dark`.

## Dashboard (Node-RED)

Needs Node.js 18 or newer.

```
npm install -g --unsafe-perm node-red
cd ~/.node-red && npm install @flowfuse/node-red-dashboard
node-red
```

1. Open http://localhost:1880, menu > Import, choose `nodered/flows.json`.
2. Double-click an MQTT-in node and click the pencil next to "EMQX Cloud". Connection tab: your EMQX address, port 8883, Use TLS ticked. Security tab: the dashboard's username and password, not the board's. Node-RED verifies the broker's certificate.
3. Deploy, then open http://localhost:1880/dashboard/plant

The page shows the connection state, the time of the last message, four gauges, four charts of the last 72 hours and a list of alerts and events. A red notification appears when the device goes offline, when an alert is raised, when no data has arrived for three periods, or when Node-RED itself loses its connection to the broker.

Node-RED keeps the broker password in `flows_cred.json` in `~/.node-red`, not in the flow. Do not commit that file.

### Keep the editor private

Out of the box Node-RED lets anyone on the same Wi-Fi open the editor at port 1880 and change the flow. In `~/.node-red/settings.js`:

- set `uiHost: "127.0.0.1",` so only this computer can open the editor and the dashboard
- uncomment the `adminAuth` block and replace the password hash with the output of `node-red admin hash-pw`

Restart Node-RED afterwards.

### Phone notification

When the soil gets dry the flow can also send a notification to a phone through [ntfy](https://ntfy.sh). It needs no account.

1. Install the ntfy app on the phone and subscribe to a topic with a long random name, for example the output of `openssl rand -hex 10` with `plant-` in front.
2. Start Node-RED with that name: `NTFY_TOPIC=plant-xxxxxxxx node-red`
3. Pull the soil sensor out of the soil. The phone shows "Your plant needs water."

The topic name works like a password, because anyone who knows it can read the notifications. That is why it comes from an environment variable and is not stored in the flow. Without `NTFY_TOPIC` nothing is sent. Only `soil_dry` is sent to the phone: `too_dark` would go off every night. There is one notification per dry spell. The flow reads the alert list in every reading, not only the alert message, so it also notifies when Node-RED was started, or the computer woke up, while the soil was already dry. If ntfy does not confirm the notification, it is tried again with a later reading. The number under the "push result" node is the answer from ntfy, 200 means accepted.

### Message log

Every message is appended, with the time it arrived, to `~/plant-monitor-logs/messages.jsonl` (set the `PLANT_LOG_DIR` environment variable before starting Node-RED to use another folder). The flow also writes a heartbeat line every minute and a line whenever its own broker connection drops or returns, so the log shows when the receiver could not hear the device. After a restart the charts are rebuilt from this file.

## 72-hour reliability test

1. Put the device where it will stay, on USB power and a Wi-Fi network you control. Check `STATUS` shows Wi-Fi connected and MQTT `0 CONNECTED`.
2. Start Node-RED on a computer that stays awake for the whole run (on macOS: `caffeinate -i node-red`, with `NTFY_TOPIC=...` in front if you use the phone notification). Do not open the serial monitor during the run: opening it resets the board. Messages sent while the computer sleeps are gone: the device cannot know nobody was listening.
3. Note the start time. Leave everything alone for 72 hours.
4. Run the analysis:

```
python3 tools/analyze_log.py ~/plant-monitor-logs/messages.jsonl --start 2026-11-20T16:00 --end 2026-11-23T16:00
```

It prints the run length, device restarts and their reset reasons, how long the broker saw the device offline, messages expected and received, the sequence numbers that never arrived, and a table with every gap and what explains it: device restart, silence followed by a restart, lost connection with readings delivered late, messages lost in transit, the receiver not listening, or the device still silent at the end of the window.

Sequence numbers only show losses between messages that arrived. Readings that were still in the board's RAM queue when it restarted, or expected while it was off, show up as the difference between "expected by time" and "received".

## Demo checklist

1. Network. eduroam does not work with the board, so turn on a phone hotspot (on an iPhone switch on "Maximize Compatibility", the board only uses 2.4 GHz). Plug the board in, type `WIFI` and enter the hotspot's name and password. The board restarts and connects.
2. Dashboard. Use the same computer that ran the 72-hour test, because the history charts are rebuilt from its log file. Start Node-RED and open http://localhost:1880/dashboard/plant
3. Type `FAST` so a reading arrives every 10 seconds.
4. Things to show:

| Do this | What happens |
|---|---|
| Pull the soil sensor out of the soil | `WATER ME`, blue LED on, alert on the dashboard, notification on the phone |
| Put it back in moist soil | the alert clears |
| Cover the photoresistor with something that lets no light through | `MORE LIGHT` |
| Shine the phone flashlight on it | `LESS LIGHT` |
| Turn the hotspot off for a minute, then on | readings wait on the board and arrive afterwards with a large `late_s` |
| Unplug the board | the dashboard shows it offline within about half a minute (Last Will) |
| Type `STATUS` | connection state and counters, no account details |

5. After the demo type `FAST` again, or restart the board, to go back to one reading every 15 minutes.

## Troubleshooting

| What you see | Likely cause | What to do |
|---|---|---|
| `Soil sensor NOT found` or `SHT40 NOT found`, values are `null` on the dashboard | a loose wire | press all four wires of that sensor in. The board tries again every minute, no restart needed |
| `Wi-Fi: connecting...` forever | wrong name or password, or a 5 GHz-only network | type `WIFI` and enter them again |
| `MQTT: failed, -2` with an `X509` line above it | the broker's certificate does not chain to the root in `include/broker_ca.h` | check the broker address. For a broker that is not EMQX Cloud, replace the root CA |
| `MQTT: failed, -2` without an `X509` line | wrong broker address, or the network blocks port 8883 | type `PROVISION`, or try another network |
| `MQTT: failed, 4` or `5` | wrong MQTT username or password | type `PROVISION` |
| The board prints `PUB ...` but the dashboard stays empty | Node-RED is not connected, or an authorization rule is missing | the MQTT nodes in the editor must show "connected". Check the three rules in the broker section |
| The boot number goes up when you look | opening the serial monitor resets the board | normal. Keep the monitor closed during the 72-hour test |
| Strange characters got saved as the Wi-Fi name | backspace or arrow keys were used while typing | type `WIFI` again and type each value in one go |
| No notification on the phone | Node-RED was started without `NTFY_TOPIC`, or the phone is subscribed to another topic | look at the number under the "push result" node, 200 means ntfy accepted it |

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
| `include/broker_ca.h` | root CA used to verify the broker |
| `lib/plant_logic/` | logic without hardware: conversions, limits, JSON, offline queue |
| `include/iot_*.h` | course helpers: pin map, OLED, serial input |
| `test/test_native/` | unit tests for `lib/plant_logic` |
| `nodered/flows.json` | dashboard, message log and phone notification |
| `tools/analyze_log.py` | reliability numbers from the message log |

## Known limits

- The root CA is compiled into the firmware. If EMQX changes its certificate authority the board stops connecting until `include/broker_ca.h` is updated and the board is flashed again.
- The certificate's validity dates are not checked by the board, only its chain and host name.
- Messages are not signed.
- Telemetry and alerts are QoS 0. A message handed to a connection that has just died is lost. For telemetry the sequence numbers make such a loss visible. An alert has no sequence number, but the `alerts` list in the next telemetry message still shows the state.
- The offline queue is in RAM. Readings still waiting in it are lost if the board restarts.
- Anyone with access to the USB port can use the serial commands, flash other firmware, or read the stored passwords out of the flash. Flash encryption and secure boot would stop that, but they burn eFuses and are not allowed on the course boards.
- The limits are the same for every plant.
- The foot-candle value is an estimate from a photoresistor, not a calibrated light meter.

Sources that helped us create this monitor:
Plant temperature: 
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
    
