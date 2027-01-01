# Power and brownouts

**In short:** on paper, the 5 V regulator on the FirstBuild adapter is rated for less current than the
ESP32-C3 can draw when its Wi-Fi transmits. Our adapter has had brownout resets. We suspect the two are
connected, but **we have not proven it**. Setting Wi-Fi transmit power to 15 dBm has kept every software
restart clean since.

This is one adapter on one fridge. It is not a finding about every adapter.

## The numbers

| | Value | Source |
|---|---|---|
| **Adapter regulator (U104, AP2204K-5.0)** | | |
| Maximum output current | **150 mA minimum, 200 mA typical** | [1] Electrical Characteristics |
| Absolute maximum output current | 250 mA (a damage limit, not a working level) | [1] Absolute Maximum Ratings |
| Voltage it needs above its output at 150 mA | 360 mV typical, 500 mV maximum | [1] Electrical Characteristics |
| Recommended input for a 5 V output | at least 6 V (output + 1 V) | [1] Note 9 |
| Status | "Not recommended for new design" | [1] page 1 |
| **ESP32-C3, peak current at 3.3 V, 25 °C** | | |
| Transmit, 802.11b, 1 Mbps, 21 dBm | **335 mA** | [2] Table 5-7 |
| Transmit, 802.11g, 54 Mbps, 19 dBm | 285 mA | [2] Table 5-7 |
| Transmit, 802.11n HT20, MCS7, 18.5 dBm | 276 mA | [2] Table 5-7 |
| Receive, 802.11n HT20 | 84 mA | [2] Table 5-7 |
| Supply Espressif recommends | **at least 500 mA** | [3] |
| **Adapter input** | labelled 4.3 V to 15 V | [4] |

The current takes this path:

`fridge RJ-45 -> load switch -> AP2204K-5.0 (5 V) -> XIAO's own 3.3 V regulator -> ESP32-C3`

The XIAO's regulator is a linear type, so it does not reduce the current: what the chip draws at 3.3 V, the
AP2204 has to supply at 5 V. Seeed rates the XIAO's 3.3 V output at 500 mA [5], so the adapter's
regulator is the smaller of the two.

## Why that is a concern, and not proof

- The transmit peaks (276 to 335 mA) are above the AP2204's rating, and above its 250 mA absolute maximum.
- But Espressif measured them transmitting 100 % of the time. Real Wi-Fi sends short bursts, and capacitors
  cover part of each one. Our firmware starts the radio at up to 20 dBm, not 21.
- The datasheet says the AP2204 has a current limit, but not at what current.
- We have never measured the fridge's supply voltage, the 5 V rail or the current.
- The same adapter made 6 software restarts at full power in November without a brownout.

## What we saw

Brownout resets on our adapter, up to 2027-01-01:

| When | What happened |
|---|---|
| 2026-12-06 | One brownout while running, after 24 hours. Transmit power was already 15 dBm. |
| 2026-12-08 | Three software restarts in a row browned out 0.65 to 2.7 s after boot, while Wi-Fi was scanning and connecting at full power. Each then started normally. |
| 2026-12-21 | One brownout at power-on, after the fridge's power was cut. The 15 dBm limit was in place. |

On 2026-12-05, just before the first one, the cable was shortened and the board was put in a case. Either
change could have played a part. We have not tested them separately.

**After a brownout the chip protects itself.** ESP-IDF lowers transmit power to 13 dBm for the next
start [6]. That probably explains why the second start always worked.

The brownout detector is set to its lowest level, about 2.5 V [7]. So the 3.3 V supply really did
drop a long way; this is not an oversensitive setting.

**Someone else has seen it too.** An owner of a FirstBuild adapter on a different GE fridge, using
different firmware, reported brownouts after updates on fridge power only [8]. They now limit transmit
power as well.

## What helped

Since 2026-12-08 the firmware applies the saved transmit power as soon as the radio starts, before it scans
for Wi-Fi. At 15 dBm, **22 of 22 software restarts have been clean** (to 2027-01-01).

It is a workaround. It leaves more margin but does not change the supply, and the 12-06 and 12-21
brownouts happened with 15 dBm set.

**New installs start at full power.** To change it, set **Bridge WiFi Transmit Power** to **15 dBm** in Home
Assistant. The bridge remembers it. If the signal is weak where your fridge is, check that Wi-Fi stays connected.

## Is it happening to you?

- **Bridge Reset Reason** reads `BROWNOUT - check bus power`.
- **Bridge Boot Count** goes up by 2 after a single restart.
- An update uploads fine, then the old version comes back.

**Do not plug in USB to add power while the adapter is on the fridge.** Both would feed the same board.

## Not answered yet

- What are the supply voltage and the 5 V rail during a transmit burst? This needs an oscilloscope; a meter is too slow.
- Was it the case, the cable or something else?
- Would a larger regulator or more capacitance on the adapter cure it? We have not tried either.

If you have measured any of this, please open an issue.

## Sources

Read on 2027-01-01.

1. Diodes Incorporated, [AP2204 datasheet](https://www.diodes.com/assets/Datasheets/AP2204.pdf), DS37168 Rev. 6-3, June 2022
2. Espressif, [ESP32-C3 datasheet](https://www.espressif.com/sites/default/files/documentation/esp32-c3_datasheet_en.pdf), v2.5
3. Espressif, [ESP32-C3 hardware design guidelines](https://docs.espressif.com/projects/esp-hardware-design-guidelines/en/latest/esp32c3/schematic-checklist.html)
4. GE Appliances, [adapter schematic v1.0](https://github.com/geappliances/home-assistant-adapter/blob/main/doc/schematic-v1.0.pdf)
5. Seeed, [XIAO ESP32C3 wiki](https://wiki.seeedstudio.com/XIAO_ESP32C3_Getting_Started/) and [schematic v1.3](https://files.seeedstudio.com/wiki/XIAO_WiFi/Resources/XIAO_ESP32C3_v1.3_SCH_260116.pdf)
6. ESP-IDF v5.5.5, [phy_init.c](https://github.com/espressif/esp-idf/blob/v5.5.5/components/esp_phy/src/phy_init.c#L931)
7. ESP-IDF v5.5.5, [Kconfig.power](https://github.com/espressif/esp-idf/blob/v5.5.5/components/esp_hw_support/power_supply/port/esp32c3/Kconfig.power). Espressif calls these levels estimates.
8. [home-assistant-bridge-esphome issue 235](https://github.com/joshualongenecker/home-assistant-bridge-esphome/issues/235)
