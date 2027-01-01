# GE Profile fridge to Home Assistant, locally (GEA3 + MQTT)

Firmware for a small ESP32 board that plugs into a GE Profile refrigerator's service port and
connects it to Home Assistant over MQTT. No cloud and no GE account.

It runs on one fridge: a **GE Profile PVD28BYNIFS**. Other recent GE fridges that use GE's
GEA3 bus may work, but none has been tested.

> Unofficial hobby project. Not made, supported or endorsed by GE Appliances or FirstBuild.
> You are plugging into your fridge's electronics: use it at your own risk.

## What you get

- **Temperatures:** fresh food, freezer, drawer, ice box, both evaporator coils, kitchen.
- **Doors, alerts and leak detection,** plus opening counts and open time per door.
- **Controls:** setpoints, Turbo Cool / Freeze, ice maker, drawer mode, lights, door alarm and more.
- **Cooling and defrost:** compressor speed, fans, valves, heaters, defrost stage and countdown.
- **Water and ice:** filter life, dispense counts, ice harvests, size of each ice refill.
- **The fridge's own fault log,** with the readings it saved when each fault happened.

About 210 entities appear through MQTT discovery.

## Hardware

- FirstBuild / GE [Home Assistant adapter](https://github.com/geappliances/home-assistant-adapter)
  ([sold by FirstBuild](https://firstbuild.com/inventions/home-assistant-adapter/))
  with a [Seeed XIAO ESP32-C3](https://wiki.seeedstudio.com/XIAO_ESP32C3_Getting_Started/).
- The adapter was sold out at FirstBuild on 2027-01-01. GE's repository above has the schematic and the
  board files, for anyone who wants to have one made.
- It plugs into the fridge's RJ-45 service port. On this model that is behind the top front hinge cover.
- GEA3 bus: 230400 baud, TX = GPIO21, RX = GPIO20.

**Never connect USB and the fridge cable at the same time.** The fridge powers the adapter.

**Possible power problem.** The adapter's 5 V regulator is rated for 150 mA (200 mA typical), and the ESP32-C3 can
peak at 335 mA when Wi-Fi transmits. Our adapter has had brownout resets. The link is suspected, not proven.
Setting **Bridge WiFi Transmit Power** to **15 dBm** has helped. See [docs/POWER_AND_BROWNOUTS.md](docs/POWER_AND_BROWNOUTS.md).

## Install

1. Install the libraries: [docs/LIBRARIES.md](docs/LIBRARIES.md).
2. Copy `FridgeMQTT/secrets.example.h` to `FridgeMQTT/secrets.h` and fill in your Wi-Fi and MQTT details.
3. In the Arduino IDE choose board **XIAO_ESP32C3**, partition scheme **Minimal SPIFFS (1.9MB APP with OTA)**,
   CPU **160 MHz**.
4. Flash over USB with the fridge cable unplugged. Then unplug USB and connect the fridge.
5. The fridge shows up in Home Assistant under MQTT as "GE Profile Fridge".

Later updates can go over Wi-Fi with `push_ota.ps1`.
**The update port (3233) has no password.** Anyone on your network can send it firmware, so keep
the board on a network you trust.

## Home Assistant files (optional)

| File | What it is |
|---|---|
| `home-assistant/fridge_health.yaml` | package: health sensors, running share, defrost tracking |
| `home-assistant/fridge_fault_log.yaml` | package: decodes the fridge's fault log |
| `home-assistant/fridge_automations.yaml` | package: the two automations that fill the fault log. Needed by the file above |
| `home-assistant/fridge_*_view.yaml` | three dashboard views |

They use the entity IDs a new install should get, worked out from the names in the firmware. That has
not been tried on a fresh Home Assistant, so check the IDs if something shows as missing. The "normal"
ranges, and the dates in the notes, are from one fridge in one kitchen; yours will differ.

Times of faults older than your install are estimates, marked `~`, and can be off by up to an hour or more
if the fridge has been without power. No phone alerts are included.

The fault table covers the codes described here in plain words. For the rest, see the fault list in
navybean-firmware, linked below.

## Documents

- [docs/ERD_REFERENCE.md](docs/ERD_REFERENCE.md): each value the bridge uses, GE's name for it, and how it was checked.
- [docs/FAULT_AND_RUN_HISTORY.md](docs/FAULT_AND_RUN_HISTORY.md): a map of the fridge's own history log.
- [docs/LIBRARIES.md](docs/LIBRARIES.md): libraries and what was changed.
- [docs/POWER_AND_BROWNOUTS.md](docs/POWER_AND_BROWNOUTS.md): the brownouts, the regulator and ESP32-C3 ratings, and what helped.

## Be careful with

- **Scanning unknown addresses.** Reading through F340-F4FF restarted this fridge's main board four times.
- **Writing to ERDs you don't know.** Some are service commands for valves, heaters and the compressor.
  The firmware refuses `0x0036` (Service Mode), which stops the cooling, but does not block the others.

## Thank you

This project stands on other people's work. Thank you to everyone below.

| Who | What it gave this project | Licence |
|---|---|---|
| [GE Appliances](https://github.com/geappliances) and FirstBuild | They built the adapter and published how their appliances talk. That made this possible. | |
| [geappliances/home-assistant-adapter](https://github.com/geappliances/home-assistant-adapter) | the hardware | BSD-3-Clause |
| [geappliances/public-appliance-api-documentation](https://github.com/geappliances/public-appliance-api-documentation) | the official names and formats of the values | BSD-3-Clause |
| [geappliances/arduino-gea3](https://github.com/geappliances/arduino-gea3) | the GEA3 library (a changed copy is included here) | BSD-3-Clause |
| [geappliances/tiny-gea-api](https://github.com/geappliances/tiny-gea-api) | the protocol code underneath it | BSD-3-Clause |
| [geappliances/home-assistant-bridge](https://github.com/geappliances/home-assistant-bridge) and [home-assistant-examples](https://github.com/geappliances/home-assistant-examples) | GE's own bridge and examples. The fridge example came from [adamaze](https://github.com/adamaze) | BSD-3-Clause |
| [doitaljosh](https://github.com/doitaljosh) | [navybean-firmware](https://github.com/doitaljosh/navybean-firmware), which explained the service values and fault codes, and a [fork](https://github.com/doitaljosh/public-appliance-api-documentation) that kept GE's 2025 names available | [no licence granted](https://github.com/doitaljosh/navybean-firmware/blob/main/LICENSING.md) / BSD-3-Clause |
| [simbaja](https://github.com/simbaja) | [gehome](https://github.com/simbaja/gehome) and [ha_gehome](https://github.com/simbaja/ha_gehome), the long-running GE integration | MIT |
| [mguaylam/esphome-gea](https://github.com/mguaylam/esphome-gea) | GE appliances in ESPHome | MIT |
| [joshualongenecker/home-assistant-bridge-esphome](https://github.com/joshualongenecker/home-assistant-bridge-esphome) | GE's bridge for ESPHome | BSD-3-Clause |
| [paulgoodjohn/home-assistant-adapter](https://github.com/paulgoodjohn/home-assistant-adapter) | work on the adapter with the older GEA2 bus | BSD-3-Clause |
| [ryanplusplus](https://github.com/ryanplusplus) | [tiny](https://github.com/ryanplusplus/tiny) and [arduino-tiny](https://github.com/ryanplusplus/arduino-tiny), which GE's libraries are built on | MIT |
| [knolleary/pubsubclient](https://github.com/knolleary/pubsubclient) | MQTT | MIT |
| [bblanchon/ArduinoJson](https://github.com/bblanchon/ArduinoJson) | JSON | MIT |
| [espressif/arduino-esp32](https://github.com/espressif/arduino-esp32) | the ESP32 core | LGPL-2.1 |

GE's technical service guide 31-9326 was also used to check readings. It is GE's document and is not included.

navybean-firmware's catalogue files are not included here. The firmware does use short names and value
labels learned from them (the "Service" values). Its author says that data may contain vendor definitions,
so please go to the source and read the note there. If you maintain one of these
projects and want something here changed, please open an issue.

## Licence

BSD 3-Clause, see [LICENSE](LICENSE). The copy of arduino-gea3 keeps GE's own licence in its folder.
