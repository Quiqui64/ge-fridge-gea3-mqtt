// FridgeMQTT V1.121.56
//
// GE Profile PVD28BYNIFS - local GEA3 bridge to MQTT / Home
// Assistant. Replaces the ge_home and smarthq cloud integrations (removed
// 2026-09-26). GE's cloud never publishes the compartment temperatures; the
// appliance puts them on this bus.
//
// HARDWARE
//   Seeed XIAO ESP32C3 on the FirstBuild "Home Assistant adapter" carrier, in the
//   fridge's RJ-45 diagnostic port (behind the top front hinge cover), on a
//   cable; the board and its antenna are not under any cover.
//   GEA3, 230400 8N1: TX = D6 = GPIO21, RX = D7 = GPIO20. The carrier's GEA2
//   front-end (GPIO9/10) is unused.
//   LEDs: all three carrier LEDs (D0/D1/D2) are held OFF. WiFi, MQTT and bus state are on MQTT only.
//
// ARDUINO IDE SETTINGS
//   Board XIAO_ESP32C3; Partition Scheme "Minimal SPIFFS (1.9MB APP with OTA)";
//   CPU 160 MHz; esp32 core 3.3.12. Library install: see ../docs/LIBRARIES.md.
//
// POWER - READ BEFORE PLUGGING ANYTHING IN
//   The carrier is powered by the fridge (V_INPUT 4.3-15 V) and is live whenever
//   the fridge is. NEVER have the RJ-45 and USB connected at the same time: pull
//   the patch cable before connecting USB. In service there is no serial port;
//   everything is reported over MQTT (diag/ topics).
//
// UPDATES - OVER THE AIR ONLY (USB must not be plugged in while the RJ-45 is in)
//   push_ota.ps1 (TCP port 3233) only - ArduinoOTA (the IDE network upload) was
//   removed in 1.121.43. No OTA password since 1.121.25.
//   The bus and MQTT are stopped for the whole flash.
//
// NETWORK
//   WiFi and broker settings are in secrets.h; hostname and client id fridge-esp32c3,
//   HA device id "fridge", topics fridge/..., commands fridge/cmd/<entity>.
//   Passwords live in secrets.h, kept out of git.
//
// PUBLISH-ON-CHANGE CONTRACT (do not violate)
//   1. Every value is gated against its last published value: unchanged -> no
//      publish, ever.
//   2. Sentinels sit outside each field's valid range, so the first genuine
//      reading always publishes.
//   3. Every STATE publish is retained, so the broker replays the values to HA after a
//      broker or HA restart. That does NOT cover a publish written into a stalled
//      connection (QoS 0) - see RE-SEND AFTER A DROP.
//   4. Liveness is the MQTT Last Will. 5. Deadbanded: RSSI (5 dB), probe and
//      0x1297 temperatures (1 F; coils 3 F plus every 32 F crossing) and humidity
//      (1 %). Compartment, drawer and setpoint temperatures publish on any change.
//
// ROBUSTNESS RULES (do not violate)
//   1. setup() never blocks; WiFi is fire-and-forget.
//   2. MQTT reconnect is a rate-limited retry (every 5 s), never a loop. One
//      attempt is bounded: TCP connect (3 s), the CONNECT write (write cap 4 s)
//      and up to 5 s per CONNACK byte - worst case ~27 s, under the 30 s watchdog.
//   3. Bus reads are asynchronous; a dead bus never stalls the network.
//   4. Exactly ONE bridge read/write in flight (busBusy). The GEA3 library also
//      queues its own subscription retains/adds and publication ACKs outside it
//      (ACKs only for publications addressed to us since 1.121.50); the wire still
//      carries one request at a time.
//   5. Writes are queued, one at a time, never blocking the poll loop, and each
//      is confirmed by reading its status ERD back.
//   6. The device rescues itself: supervisor() escalates and finally reboots.
//
// WRITES
//   Setpoints, turbo cool/freeze, sabbath and enhanced sabbath, control lock,
//   presence sensing, recess light (steady and on approach) and its brightness,
//   interior light, ice maker, drawer mode, night snack, door alarm and its delay,
//   sound level, demand response.
//   DELIBERATELY OMITTED: the appliance "Power" ERD - writing it can stop the
//   fridge cooling. erd_write refuses 0x0036 (Service Mode: every load off).
//
// VERSION HISTORY: kept privately. Notes in this file that name other documents
// (CHANGELOG, CENSUS_RESULTS, THEORY, reviews) refer to that private history.
//

#include <Arduino.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include <esp_system.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <Update.h>     // the TCP flash path (ArduinoOTA used to pull it in)
#include <esp_task_wdt.h>
#include <esp_heap_caps.h>   // largest free block
#include <esp_wifi.h>   // power-save / TX-power readback
#include <esp_log.h>    // esp_log_set_vprintf - ESP-IDF error lines into the event log
#include <esp_core_dump.h>   // LAST CRASH REPORT
#include <freertos/queue.h>   // MQTT command queue
#include <lwip/sockets.h>   // send()/select() for the MQTT write cap

// The MQTT-drop hunt's instruments (stall probe, drop timing recorder, net_quiet,
// the [HB] and [RXW] log lines, rx_dump, the always-on event log) were removed in
// 1.121.29; the last source with them is V1.121.28. RX WATCH, the WiFi sniffer,
// was removed in 1.121.31 (MQTT dropped 41 s after boot), restored in 1.121.32,
// and removed again in 1.121.41 as a test - see BEACON TIMEOUTS.

#include <esp_event.h>   // the driver's beacon-timeout event
#include <errno.h>
// The PATCHED GEA3 library, kept in the sketch (src/arduino-gea3/README.md):
// it listens to every frame on the bus. A fresh install of the IDE library would
// silently lose that, so the build must never pick the installed copy.
#include "src/arduino-gea3/GEA3.h"
#include <Preferences.h>

// ============================================================================
// CONFIG
// ============================================================================

#include "secrets.h"   // WIFI_SSID, WIFI_PASSWORD, MQTT_HOST, MQTT_USER, MQTT_PASSWORD - kept out of git
static const uint16_t MQTT_PORT  = 1883;

static const char* HOSTNAME       = "fridge-esp32c3";
static const char* MQTT_CLIENT_ID = "fridge-esp32c3";
static const char* TOPIC_ROOT     = "fridge";
static const char* TOPIC_AVAIL    = "fridge/status";
static const char* TOPIC_CMD      = "fridge/cmd";

static const char* DEVICE_IDENTIFIER   = "fridge";
static const char* DEVICE_NAME         = "GE Profile Fridge";
static const char* DEVICE_MANUFACTURER = "GE Appliances";
// The model as the appliance reports it in ERD 0x0001 - WITH the I.
static const char* DEVICE_MODEL        = "PVD28BYNIFS (local GEA3 bridge)";
static const char* DEVICE_SW_VERSION   = "1.121.56";

// tiny_stream_uart sends exactly ONE byte per gea3.loop() call, so an N-byte
// packet needs N calls. Burst the stack at least this many times per pass to get
// a whole packet onto the wire in one go - see busService().
static const uint8_t  BUS_SERVICE_CALLS = 64;
static const uint32_t BUS_SERVICE_CAP_MS = 20;   // hard wall-clock cap
// Scheduler tick for bus reads. Each tick sends at most one read, so reads stay
// spaced with one in flight; each lane has its own interval (thermistors 60 s,
// probes ~4.6 min, diag items ~7 min, service values ~3.3 min) and an idle tick
// sends nothing.
static const uint32_t GEA3_POLL_MS      = 2000;
// Probe rotation: one probe read every 21 s, so each of the 13 rotated probe ERDs
// is read about every 4.6 minutes (see PROBE_ERDS).
static const uint32_t PROBE_POLL_MS     = 21000;
// A bus read waits 250 ms per try, 1 + 3 tries. (The library default of 10
// retries = 11 tries held the bus for 2.75 s per unanswered ERD.)
static const uint32_t GEA3_REQ_TIMEOUT_MS = 250;
static const uint8_t  GEA3_REQ_RETRIES    = 3;
static const uint32_t MQTT_RETRY_MS = 5000;
// Diagnostics are checked every 2 minutes and published only on change.
static const uint32_t DIAG_MS       = 120000;
// Diagnostic ERDs are lifetime counters / last-cycle snapshots: one read every
// DIAG_POLL_MS, on the first free tick after it is due. 12 entries; the two static
// ones (filter type, model info) drop out once published (1.121.49, diagStaticDone()),
// so the other 10 are read about every 6 min. (Until 1.121.29 this counted ticks, and only the ticks no
// other lane had used: each entry really came round every 9.6 min, measured.)
static const uint32_t DIAG_POLL_MS = 36000;

//  recovery tuning 
static const uint32_t WDT_TIMEOUT_MS   = 30000;   // hardware task watchdog
static const uint32_t MQTT_DEADMAN_MS  = 1800000; // WiFi up, broker gone 30 min

// EVENT LOG. There is no serial port in service, so LOG() lines go into a ring
// buffer that loop() drains to fridge/log, where HA's history keeps them. Every
// line is an event except the routine "[PUB] fridge/... = value" lines, which are
// kept only while fridge/cmd/log_stream is ON. Lines leave the ring only while
// log_stream is ON, so the ring is what a later log_stream ON shows of the
// past: 48 lines x 144 bytes = 6.9 KB (1.121.29; it was 128 lines, 18 KB).
static const size_t   LOG_RING_LINES = 48;    // logHead/logTail are uint8_t: keep <= 255
static const size_t   LOG_LINE_MAX   = 144;

// A GEA3 read is GEA3_REQ_TIMEOUT_MS x (1 + GEA3_REQ_RETRIES) = 1 s once it is
// on the wire; a library retain/add queued ahead of it can add up to another
// 1 s, so ~2 s worst case. Ten seconds means a callback was genuinely lost.
static const uint32_t BUS_BUSY_TIMEOUT_MS = 10000;

// The carrier's three LEDs (schematic v1.0: D0 = Z103 via 620 R, D1 = Z102 and
// D2 = Z101 via 330 R). Driven LOW at boot and never lit (1.121.24).
static const uint8_t LED_HEARTBEAT = D0;
static const uint8_t LED_MQTT_PIN  = D1;
static const uint8_t LED_WIFI_PIN  = D2;

// The one bus configuration this appliance answers on (carrier schematic v1.0,
// "MAIN MICRO / SEEED ESP32C3"): GEA3 TX = D6 = GPIO21, RX = D7 = GPIO20,
// 230400 baud. (GEA2 would be D9/GPIO9 and D10/GPIO10 at 19200 - unused.)
static const int8_t   BUS_TX_PIN = 21;
static const int8_t   BUS_RX_PIN = 20;
static const uint32_t BUS_BAUD   = 230400;

// An ERD is treated as absent after this many NOT SUPPORTED answers. A timeout
// says nothing about the ERD and does not count.
static const uint8_t ABSENT_AFTER_FAILURES = 3;

// ============================================================================
// ERD TABLES
// ============================================================================

//  ON/OFF ERDs: one byte, 00 off / 01 on / FF not applicable 
struct OnOffErd {
  uint16_t    erd;      // read this one for state
  uint16_t    wErd;     // write this one; 0 = same as erd
  const char* sub;
  const char* oid;
  const char* name;
  bool        writable;
  const char* icon;
};
static const OnOffErd ONOFF_ERDS[] = {
  { 0x0009, 0,      "sabbath",          "sabbath",          "Sabbath Mode",     true,  "mdi:star-david" },
  // Turbo Cool / Turbo Freeze: read the response ERD, write the request ERD (the
  // documented 0x100F / 0x100E are not supported on this appliance).
  { 0x120D, 0x120C, "turbo_cool",       "turbo_cool",       "Turbo Cool",       true,  "mdi:snowflake-alert" },
  { 0x121B, 0x121A, "turbo_freeze",     "turbo_freeze",     "Turbo Freeze",     true,  "mdi:snowflake-alert" },
  { 0x1223, 0x1222, "presence_sensing", "presence_sensing", "Presence Sensing", true,  "mdi:motion-sensor" },
  { 0x1226, 0,      "presence_sensed",  "presence_sensed",  "Presence Sensed",  false, "mdi:motion-sensor-off" },
  // Door alarm: 0x1228 status / 0x1227 request.
  { 0x1228, 0x1227, "door_alarm",       "door_alarm",       "Door Alarm",       true,  "mdi:bell-alert" },
  // RECESS LIGHT, steady mode (GE: "Kitchen Illumination"). There is ONE bulb,
  // the dispenser recess light, with two independent ways to light it:
  //   0x1255 / 0x1256  steadily, with nobody present (this entry)
  //   0x1224 / 0x1225  on approach (proximity_light below)
  // Both need brightness 0x129E above 0; it ships at 0.
  // Reads the pushed status 0x1256, writes the request 0x1255.
  // objectId stays "kitchen_illum": "recess_light" is a retired id (CHANGELOG.md,
  // "Retired object ids"). The display name is set in HA's entity registry.
  { 0x1256, 0x1255, "light/kitchen",    "kitchen_illum",    "Recess Light", true, "mdi:lightbulb-on-outline" },
  // ICE MAKER: 0x1217 status / 0x1216 request (GE 2025: "Ice Maker 1 On Off"), mapped
  // 2026-09-06 by toggling it at the panel. The documented 0x100A answers nothing.
  { 0x1217, 0x1216, "ice_maker_fridge", "ice_maker_fridge", "Ice Maker",        true,  "mdi:cube-outline" },
  // CONTROL LOCK is 0x0004 ("Control User Interface Locked", GE's common range),
  // not 0x102C. It is an ENUM: 01 = locked, 02 = NOT locked. Off is 0x02, never
  // 0x00 - the write path in onMqttMessage() special-cases it.
  { 0x0004, 0,      "control_lock",     "control_lock",     "Control Lock",     true,  "mdi:lock" },
  // RECESS LIGHT ON APPROACH (GE: "Presence Sensed Activates Recess Light"):
  // 0x1225 status / 0x1224 request. It is the LINK between the presence sensor
  // and the lamp. The chain:
  //   0x1222 Presence Sensing  - does the sensor run at all
  //   0x1224 this              - is the sensor wired to the lamp
  //   0x1255 Recess Light      - lamp on steadily, independent of presence
  //   0x129E Brightness        - at 0 nothing shows via either path
  // Turning THIS off keeps presence available as data (0x1226) while the lamp
  // stays dark. objectId stays "proximity_light"; the display name is set in HA.
  { 0x1225, 0x1224, "proximity_light",  "proximity_light",  "Recess Light on Approach", true, "mdi:motion-sensor" },
  // Before adding an entity for an ERD that answers, check the appliance's own
  // feature manifest (0x0092-0x0096): GE ships one firmware across the platform,
  // so the main board answers addresses whose hardware is not fitted.
  { 0x004F, 0,      "enhanced_sabbath", "enhanced_sabbath", "Enhanced Sabbath", true,  "mdi:star-david" },
  // Nighttime Snack: 0x122A status / 0x1229 request.
  { 0x122A, 0x1229, "night_snack",      "night_snack",      "Nighttime Snack Mode", true, "mdi:weather-night" },
};
static const size_t ONOFF_COUNT = sizeof(ONOFF_ERDS) / sizeof(ONOFF_ERDS[0]);

//  Per-door "V2" ERDs: 0 closed, 1 open, 255 not applicable 
struct DoorErd { uint16_t erd; const char* sub; const char* oid; const char* name; };
// Mapped by opening one door at a time (2026-09-05). Note the numbering:
// 0x120E = RIGHT fresh food door, 0x125C = LEFT, 0x125B = door-in-door.
// Door states are pushed by the appliance; nothing polls them.
static const DoorErd DOOR_ERDS[] = {
  { 0x120E, "door/fresh_food_right", "fresh_food_door_right", "Fresh Food Door (Right)" },
  { 0x125C, "door/fresh_food_left",  "fresh_food_door_left",  "Fresh Food Door (Left)" },
  { 0x125B, "door/door_in_door",     "door_in_door",          "Door-in-Door" },
  { 0x120F, "door/freezer",          "freezer_door",          "Freezer Door" },
  { 0x125D, "door/convertible",      "convertible_door",      "Convertible Drawer" },
};
static const size_t DOOR_COUNT = sizeof(DOOR_ERDS) / sizeof(DOOR_ERDS[0]);

// Alert bits in the ACTIVE half of ERD 0x122E (payload byte 16 on). Notification
// n is bit (n % 8) of byte (n / 8), LSB first. Check: the supported mask
// 7F510000 decodes to exactly this fridge's features (bits 0-6, 8 leak, 12, 14).
struct AlertBit { uint8_t idx; uint8_t bit; const char* sub; const char* oid; const char* name; };
static const AlertBit ALERT_BITS[] = {
  { 0, 0, "alert/fresh_food_door",       "alert_fresh_food_door",       "Fresh Food Door Alert" },
  { 0, 1, "alert/freezer_door",          "alert_freezer_door",          "Freezer Door Alert" },
  { 0, 2, "alert/filter_order",          "alert_filter_order",          "Order Water Filter" },
  { 0, 3, "alert/filter_replace",        "alert_filter_replace",        "Replace Water Filter" },
  { 0, 4, "alert/fresh_food_high_temp",  "alert_fresh_food_high_temp",  "Fridge Too Warm" },
  { 0, 5, "alert/freezer_high_temp",     "alert_freezer_high_temp",     "Freezer Too Warm" },
  // "Ice Maker 1" is the fresh-food door maker, the only one this unit has. The
  // object id is kept so the existing HA entity keeps its history.
  { 0, 6, "alert/ice_maker_1_full",      "alert_ice_maker_1_full",      "Ice Bucket Full" },
  { 0, 7, "alert/ice_maker_0_full",      "alert_ice_maker_0_full",      "Ice Maker 0 Full" },
  { 1, 0, "alert/leak_detected",         "alert_leak_detected",         "Leak Detected" },
  { 1, 1, "alert/pitcher_leak",          "alert_pitcher_leak",          "Potential Pitcher Leak" },
  { 1, 2, "alert/pitcher_low_flow",      "alert_pitcher_low_flow",      "Pitcher Low Flow" },
  { 1, 3, "alert/drawer_temp_met",       "alert_drawer_temp_met",       "Drawer Temperature Met" },
  { 1, 4, "alert/freezer_door_opened",   "alert_freezer_door_opened",   "Freezer Door Opened" },
  { 1, 5, "alert/ice_maker_2_full",      "alert_ice_maker_2_full",      "Ice Maker 2 Full" },
  { 1, 6, "alert/convertible_opened",    "alert_convertible_opened",    "Convertible Door Opened" },
  { 1, 7, "alert/bottle_chill",          "alert_bottle_chill",          "Bottle Chill Alarm" },
  { 2, 0, "alert/secondary_drawer_temp", "alert_secondary_drawer_temp", "Secondary Drawer Temp Met" },
  { 2, 1, "alert/secondary_convertible", "alert_secondary_convertible", "Secondary Convertible Opened" },
  // GE's spec lists 22 notifications; gehomesdk stops at 18. Bit order
  // continues naturally into active byte 2.
  { 2, 2, "alert/water_tank_low",        "alert_water_tank_low",        "Water Tank Low Level" },
  { 2, 3, "alert/water_tank_refresh",    "alert_water_tank_refresh",    "Water Tank Refresh" },
  { 2, 4, "alert/feature_pan_high_temp", "alert_feature_pan_high_temp", "Feature Pan Too Warm" },
  { 2, 5, "alert/feature_pan2_high_temp","alert_feature_pan2_high_temp","Secondary Feature Pan Too Warm" },
};
static const size_t ALERT_COUNT = sizeof(ALERT_BITS) / sizeof(ALERT_BITS[0]);
// alertIsState() is defined further down, after namedProbe(): the .ino prototype
// generator puts every prototype above the FIRST function.

// CONVERTIBLE DRAWER MODES, read off the appliance's own preset table (0x1246 /
// 0x1249 / 0x124C / 0x124F, each [tempF x100 x3, mode_code, 00]); the service
// manual (31-9326 p11) lists the same 29/33/37/42. ha_gehome's codes are off by
// one for this fridge. Four modes only - the drawer has four buttons. There is
// NO numeric drawer setpoint. 0x105E is the drawer temperature (display-grade);
// the raw drawer thermistor is 0x12F1.
struct DrawerMode { uint8_t code; const char* label; int8_t tempF; };
static const DrawerMode DRAWER_MODES[] = {
  { 0x04, "Meat",          29 },
  { 0x05, "Beverage",      33 },
  { 0x06, "Snack",         37 },
  { 0x07, "Wine",          42 },
};
static const size_t DRAWER_MODE_COUNT = sizeof(DRAWER_MODES) / sizeof(DRAWER_MODES[0]);

// ERD constants for the hand-written handlers.
// Compartment temperatures, degF x100 - display-grade (smoothed, as on the panel).
// Not 0x1004, which is whole degrees.
static const uint16_t ERD_FF_ACTUAL     = 0x105C;   // i16 degF*100
static const uint16_t ERD_FZ_ACTUAL     = 0x105D;   // i16 degF*100

// WATER FILTER VOLUME: 0x126E remaining / 0x12A3 used, 4-byte BE, always summing
// to FILTER_VOL_TOTAL. A volume counter, proved by dispensing a measured litre
// (6,545 counts vs ~117 of background drift; the background is the icemaker).
// The documented 0x1009 (and 0x101C, no air filter on this unit) are absent.
// Named "Volume Remaining", not "Filter Life": GE rates the XWFE at 6 months OR
// 170 gallons and shows the worse of the two - see publishCombinedLife().
static const uint16_t ERD_FILTER_VOL_REMAIN = 0x126E;
static const uint32_t FILTER_VOL_TOTAL      = 2176000UL;
// COUNTERS and status ERDs the appliance publishes. The door counters live at
// 0x1279-0x128B (the documented 0x1101 is not supported). Most are pushed;
// the door open times (0x127B, 0x1285-0x1287, 0x1289, 0x128A), 0x0700, the
// defrost clock 0x12AE, 0xFE9A and 0x1273 are not and are read in DIAG_POLL.
// width: 1, 2 or 4 bytes, big-endian unsigned.
struct CounterErd {
  uint16_t    erd;
  uint8_t     width;
  const char* sub;
  const char* oid;
  const char* name;
  const char* unit;      // nullptr = plain count
  const char* icon;
};
static const CounterErd COUNTER_ERDS[] = {
  // door1 = right, door2 = left, door3 = door-in-door (mapped one door at a time).
  // Topics and object ids keep the old numbering, so entity ids do not change.
  { 0x127A, 4, "count/ff_door1",  "cnt_ff_door1",  "Fresh Food Right Door Openings", nullptr, "mdi:door" },
  { 0x1279, 4, "count/ff_door2",  "cnt_ff_door2",  "Fresh Food Left Door Openings",  nullptr, "mdi:door" },
  { 0x1288, 4, "count/ff_door3",  "cnt_ff_door3",  "Door-in-Door Openings",          nullptr, "mdi:door" },
  { 0x127C, 4, "count/fz_door1",  "cnt_fz_door1",  "Freezer Door Openings",      nullptr, "mdi:door" },
  { 0x128B, 4, "count/drawer",    "cnt_drawer",    "Convertible Drawer Openings",nullptr, "mdi:dresser" },
  { 0x12D0, 2, "count/turbo_cool","cnt_turbo_cool","Turbo Cool Cycles",          nullptr, "mdi:snowflake-alert" },
  { 0x12D1, 2, "count/turbo_frz", "cnt_turbo_frz", "Turbo Freeze Cycles",        nullptr, "mdi:snowflake-alert" },
  // Total seconds the drawer has been open since first power-up (feature manifest
  // 0x0093 bit 29).
  { 0x128A, 4, "count/drawer_time","cnt_drawer_time","Convertible Drawer Open Time","s","mdi:timer-sand" },
  // The same total for the other doors (GE-documented; not pushed - diag lane).
  // Doors matched 2026-10-31 by setting each ERD's rise beside HA's door-open
  // seconds for 13:15-20:45: right 203/212 s, left 351/363, freezer 29/30,
  // door-in-door 20/20; 0x127B = either fresh food door open, 413 vs 408.
  { 0x1285, 4, "count/ff_door1_time","cnt_ff_door1_time","Fresh Food Right Door Open Time","s","mdi:timer-sand" },
  { 0x1289, 4, "count/ff_door2_time","cnt_ff_door2_time","Fresh Food Left Door Open Time", "s","mdi:timer-sand" },
  { 0x1287, 4, "count/ff_door3_time","cnt_ff_door3_time","Door-in-Door Open Time",         "s","mdi:timer-sand" },
  { 0x127B, 4, "count/ff_doors_time","cnt_ff_doors_time","Fresh Food Doors Open Time",     "s","mdi:timer-sand" },
  { 0x1286, 4, "count/fz_door1_time","cnt_fz_door1_time","Freezer Door Open Time",         "s","mdi:timer-sand" },
  // 0x1259 is in this table for PUBLISHING only: it is the status half of a
  // writable control, declared as a number entity (see ERD_DOOR_ALARM_DELAY_REQ).
  { 0x1259, 1, "info/door_alarm_min","door_alarm_minutes","Door Alarm Delay",    "min",   "mdi:timer-alert" },
  // Icemaker harvests (identified 2026-10-18; 7 cubes per harvest). Pushed. The
  // lifetime counters went back to 0 at the 10-17 power cut and not at the 12-21
  // one; total_increasing treats a drop as a meter reset.
  { 0x12A1, 4, "count/ice_harvests", "ice_harvests", "Icemaker Harvests", nullptr, "mdi:cube-outline" },
  // GE "Reset Count": how many times the fridge's main board restarted. Not pushed
  // (diag lane). A jump = the fridge itself restarted.
  { 0x0700, 4, "appliance/reset_count", "fridge_reset_count", "Fridge Board Resets", nullptr, "mdi:restart-alert" },
  // THE DEFROST CLOCK (1.121.27). GE 2025 names: 0x12AE "Defrost Timer Value in
  // Seconds" (NOT pushed - diag lane), 0x12AF "Defrost target minutes" (pushed).
  // 0x12AE = seconds of compressor run plus weighted door-open time: 99.1 s per
  // second any fresh food door is open (right, left and door-in-door as one),
  // 367.7 per freezer second, 98.0 per drawer second (least squares, 22 door
  // steps 11-07/08; 13 more on 11-09 fit the same). After a defrost the door
  // time is held until 12.0 h of run, then added in one step. A defrost starts
  // the second 0x12AE reaches 0x12AF x 60 (proven on #14, 11-08 16:48:41), and
  // it resets to 0 at defrost stage 5. 0x12AF read 4320 min (72 h) on every
  // read 11-07..11-10. total_increasing treats the reset as a new cycle. HA
  // turns the pair into "next defrost" (Fridge/ha/fridge_health.yaml).
  // CENSUS_RESULTS.md "11-08 (18:40)" and "11-09 (18:25)".
  { 0x12AE, 4, "defrost/clock_s",    "defrost_clock",        "Defrost Clock",        "s",   "mdi:timer-outline" },
  { 0x12AF, 2, "defrost/target_min", "defrost_clock_target", "Defrost Clock Target", "min", "mdi:flag-checkered" },
  // Pushed lifetime dispense counters, one step per dispense (identified 11-01
  // from 10 days of history; a cubed / crushed / AutoFill test at the dispenser).
  // Topics and objectIds keep their old "unknown" names so the HA entity_ids and
  // history stay; only the display names changed (1.121.25).
  { 0x127F, 4, "count/unknown_127f", "counter_127f", "Cubed Ice Dispenses",   nullptr, "mdi:counter" },
  { 0x1280, 4, "count/unknown_1280", "counter_1280", "Crushed Ice Dispenses", nullptr, "mdi:counter" },
  { 0x1281, 4, "count/unknown_1281", "counter_1281", "Water Dispenses",       nullptr, "mdi:counter" },
  { 0x1282, 4, "count/unknown_1282", "counter_1282", "AutoFill Dispenses",    nullptr, "mdi:counter" },
  // NOT 0x0702 (appliance uptime): it ticks every second - 86,400 publishes a day.
  // Read it on demand with fridge/cmd/erd_read 0702.
};
static const size_t COUNTER_COUNT = sizeof(COUNTER_ERDS) / sizeof(COUNTER_ERDS[0]);
static int32_t counterShadow[COUNTER_COUNT];

static const uint16_t ERD_DRAWER_SELECT = 0x1254;
// The matching REQUEST, one below the status - the pattern every control
// on this appliance follows. Writable; 0x1020 never was.
static const uint16_t ERD_DRAWER_SELECT_REQ = 0x1253;
// Interior light: 0x121F setting / 0x121E request (the documented 0x1024 answers
// nothing).
static const uint16_t ERD_INTERIOR_LT     = 0x121F;   // status, was 0x1024
static const uint16_t ERD_INTERIOR_LT_REQ = 0x121E;   // writable request
// Recess light brightness: 0x129F status / 0x129E request, 0-100. At 0 the lamp
// stays dark on both paths (steady 0x1255 and on approach 0x1224).
static const uint16_t ERD_RECESS_LT       = 0x129F;   // brightness setting
static const uint16_t ERD_RECESS_LT_REQ   = 0x129E;   // writable request, 0-100
static const uint16_t ERD_ALERTS        = 0x122E;
// GRID COOLING MODE (GE 2025: "Grid Determined Cooling Mode"): what the
// controller is cooling - 0 off, 1 fresh food (both coils), 2 freezer only. It
// is NOT the 3-way valve's position (a stepper with no feedback) and it does
// NOT mark a defrost: it does not change when one starts (#12 and #13, 11-07).
// Defrosts are 0x12B2 below. Topic and object id keep "cooling_state".
// Published as the raw byte - the HA entity's history is keyed on it. Pushed.
static const uint16_t ERD_COOLING_STATE = 0x1295;
// DEFROST as the main board itself reports it (both pushed). GE 2025 names: 0x12B2
// "Defrost State" (0 Idle, 1 Prechill Prep, 2 Prechill, 3 Heater On, 4 Dwell, 5 Post
// Dwell, 6 Disabled), 0x12B3 "Defrost Heater State is On".
// Matched to HA history over defrosts #10-#12 (Fridge/CENSUS_RESULTS.md):
//   0x12B2 stage: 3 = compressor stops and the heater comes on; 4 = freezer
//          heater off at the 59 F coil cut-off; 5 = compressor back on (~7 min
//          later), fans still off; 0 = fans back (~10 min later), done.
//          1 and 2 arrive when the defrost clock 0x12AE reaches its target
//          (#14, 11-08): in the same second in 4 of the 5 defrosts 11-12..18,
//          6.5 min apart on 11-15 (11:41:58 / 11:48:29 local, HA history).
//          The compressor keeps running until 3. That gap was 3 min on #13,
//          26.1 min on #14 and 17-30 min 11-12..18 (GE's manual caps
//          pre-chill at 10 min); what sets it is unknown.
//   0x12B3 freezer defrost heater: 1 from the compressor stop to the 59 F
//          cut-off: the real heater (the bridge's coil-threshold flag, which
//          came on about 21 min late, was removed in 1.121.32).
// Stage published raw, like the mode byte; the heater as on/off (1.121.26).
static const uint16_t ERD_DEFROST_STAGE  = 0x12B2;
static const uint16_t ERD_DEFROST_FZ_HTR = 0x12B3;
// TWO MORE PUSHED FLAGS, named entities since 1.121.30 (they were change-watch
// lines before). Neither is GE-named; both were identified from history.
//   0x12F4 the fresh-food defrost heater: 01 two to three seconds after stage
//          3, 00 in the minute the fresh-food coil passes 44 F (21.8 min on
//          #16, 22.4 on #17; coil 43.10 -> 46.57 F across the off time on #17).
//          Guide 31-9326 p.22: that heater "remains on until the refrigerator
//          evaporator is 44 F". 2 of 2. Its minute counter 0x12F5 stays in the
//          change watch.
//   0xFC5C water running at the dispenser: on for 28 of 28 water / AutoFill
//          dispenses 11-11..12 and for none of the 25 icemaker fills. Out of
//          the change watch since 1.121.36: HA's water-flow sensor reads this
//          entity since 2026-11-21 (it read the "FC5C:1:01" / ":00" lines).
//          It is in erdIsTracked()'s pushed list - without that the receive
//          path drops it.
static const uint16_t ERD_DEFROST_FF_HTR = 0x12F4;
static const uint16_t ERD_DISP_WATER     = 0xFC5C;
// PRESENCE SENSED (0x1226) IS AN EVENT, NOT A STATE (GE 2025 spec: update class
// "event", "Used to report that a presence is sensed"). While someone stands at
// the dispenser the board sends it as pulses about every 2 s: 4,892 changes in
// the 10 days to 11-14, 57 % of the off periods under a second. Published as it
// came, it was the top talker (436 of 3,784 state changes a day). Since
// 1.121.30 the entity goes ON at the first pulse and OFF once the board has
// reported nothing for PRESENCE_HOLD_MS - see onPresence().
static const uint16_t ERD_PRESENCE     = 0x1226;
static const uint32_t PRESENCE_HOLD_MS = 10000;
// MORE OF THE BOARD'S OWN STATE (1.121.28).
//   0x12B1 GE "Freezer Abnormal Defrost Flag is Set". Pushed. Never seen set: the
//          12-16 abnormal defrost was the fresh-food side's (flag 0x12F3, in the
//          change watch).
//   0x12A6 GE "Freezer Ice Rate Is Active". Pushed.
//   0x1296 GE "Grid Determined Cooling Speed": 0 Off, 1 Low, 2 Mid, 3 High,
//          4 PullDown. Pushed. It is the controller's demand, not the
//          compressor command (#14: High while the heater ran with the
//          compressor held off). Published raw, like the mode byte.
//   0xFE9A the fresh-food evaporator fan control: GE's FF_EVAP_FAN_STATUS (SmartHQ
//          Service catalog, 12-31), [control type][pad][target rpm, 2 bytes]. NOT pushed
//          (diag lane). Door test 11-10, 4 of 4: it stops for either fresh
//          food door and not for the freezer drawer. Published as target rpm.
//   0x1273 GE "Ambient Humidity Percent" x100: the dispenser board's room-air
//          sensor (service test 40). NOT pushed (diag lane). Sent on a 1.00 %
//          move, like the temperatures. Its dew point agreed with
//          a second sensor in the same room.
static const uint16_t ERD_DEFROST_ABNORMAL = 0x12B1;
static const uint16_t ERD_ICE_RATE         = 0x12A6;
static const uint16_t ERD_COOLING_SPEED    = 0x1296;
static const uint16_t ERD_FF_FAN_CONTROL   = 0xFE9A;
static const uint16_t ERD_AMBIENT_HUMIDITY = 0x1273;
// EVERY ICE REFILL IS MEASURED (1.121.45): how
// long the ice maker's water valve was open and how much water went through it.
//   0x12DE GE "Ice Maker 1 Water Valve Resolved Vote": 1 open, 0 closed. Pushed,
//          both edges. It opens as the harvest counter steps.
//   size   the drop in 0x126E over the refill. The board updates 0x126E once, just
//          after the valve closes (raw capture 12-24 12:05: 532 counts = 2.59 oz),
//          so the result is worked out ICE_SETTLE_MS later. No water reads 0.00.
// Water poured at the dispenser runs through the same meter: a refill with a pour
// in it gets a time and no size (the entity keeps the refill before).
// Why: refills grew from 1.4 to 2.2 oz from 11-24 to 12-24 and fault F0746 is set
// as a long one ends (CENSUS_RESULTS.md "12-24").
static const uint16_t ERD_ICE_VALVE = 0x12DE;
static const uint32_t ICE_SETTLE_MS = 3000;
// Door alarm delay: 0x1259 status / 0x1258 request; limits from 0x125A (max 15
// min, default 2). The Door Alarm Enable pair 0x1228 / 0x1227 answers but is not
// in the feature manifest; whether writing it OFF silences the alarm is untested.
static const uint16_t ERD_DOOR_ALARM_DELAY   = 0x1259;   // status
static const uint16_t ERD_DOOR_ALARM_DELAY_REQ = 0x1258;   // writable request
static const int      DOOR_ALARM_MIN_MIN = 1;
static const int      DOOR_ALARM_MAX_MIN = 15;       // from 0x125A byte 0

// SETPOINTS (found by changing the panel and diffing the publications):
//   0x1201 FF [min 34, max 42, default 37]   0x1202 FF setpoint, whole degF
//   0x1204 FZ [min -6, max  5, default  0]   0x1205 FZ setpoint, whole degF
// Writes go to the REQUESTS 0x1200 / 0x1203 (idle 0x7F); the board applies them
// and reports the status. The documented 0x1005 pair is NOT supported here.
static const uint16_t ERD_FF_LIMITS_12  = 0x1201;
static const uint16_t ERD_FF_SETPOINT_REQ = 0x1200;   // write here (idle 0x7F)
static const uint16_t ERD_FF_SETPOINT   = 0x1202;    // status: read / pushed
static const uint16_t ERD_FZ_LIMITS_12  = 0x1204;
static const uint16_t ERD_FZ_SETPOINT_REQ = 0x1203;   // write here (idle 0x7F)
static const uint16_t ERD_FZ_SETPOINT   = 0x1205;    // status: read / pushed
static const uint16_t ERD_ENERGY_WH     = 0xD030;
static const uint16_t ERD_POWERED_MIN   = 0xE102;   // lifetime powered minutes (GE: "Powered ON Time")
static const uint16_t ERD_RESET_REASON  = 0x0701;   // GE Reset Reason (source enum + metadata)
static const uint16_t ERD_SERIAL        = 0x0002;
// Sound level: 0x0903 state / 0x0902 request (GE's common range). 0x0904 reports
// 3 levels, so the range is 0..2. The documented 0x000A answers nothing.
static const uint16_t ERD_SOUND_LEVEL     = 0x0903;   // state, was 0x000A
static const uint16_t ERD_SOUND_LEVEL_REQ = 0x0902;   // writable request
static const uint16_t ERD_FILTER_TYPE   = 0x1019;
static const uint16_t ERD_DEMAND_RESP   = 0xD006;

static const uint16_t ERD_MODEL_INFO    = 0x101D;   // refrigerator model info
static const uint16_t ERD_SERVICE_MODE  = 0x0037;   // read-only; 0x0036 writes it
// 0x105E is the drawer temperature the board regulates on - not a setpoint,
// and display-grade like 0x105C/0x105D. The raw drawer thermistor is 0x12F1.
static const uint16_t ERD_DRAWER_DISPLAY = 0x105E;  // drawer temp (display-grade)
// 0x102A is GE's "Defrost Delay" (2025 spec), [start hour, end hour]: 0x12 0x16 =
// 18:00-22:00. Older notes, topics and object ids call it the demand-response
// (DR) window: the values matched GE's cloud entities and the DR history. Not a
// temperature.
static const uint16_t ERD_DR_WINDOW      = 0x102A;

// THERMISTOR PROBES, read by the probe rotation - none is pushed except 0x12A0.
// Named ones are in NAMED_PROBES / RAW_PROBES; the rest publish as "Probe
// 0x____" until history proves what they are. Identified: 0x1271 freezer coil,
// 0x1275 fresh food coil, 0x126F FF air outlet, 0x1270 freezer air, 0x12F1
// drawer, 0x1272 / 0x12AD ambient. GE 2025 names (erdspec_ge_2025): 0x1290 freezer
// ADJUSTED setpoint, 0x1291 freezer RESOLVED setpoint, 0x1292 freezer shift.
// The five thermistor-lane ERDs stay listed for their entities and shadows; the
// rotation skips them. A "probe" that never moves is a constant, not a
// thermistor - check its history before naming it.
static const uint16_t PROBE_ERDS[] = {
  0x126F, 0x1270, 0x1271, 0x1272, 0x1275, 0x127D,
  0x1290, 0x1291, 0x1292,
  0x12A9, 0x12AB, 0x12AD,
  0x12B4, 0x12B5, 0x12B6,
  0x12F1, 0x12F2, 0x12A0,
  0x1297,   // 30-byte block = 15 int16 fields
};
static const size_t PROBE_COUNT = sizeof(PROBE_ERDS) / sizeof(PROBE_ERDS[0]);

// IDENTIFIED probes - Service Mode thermistor tests (service manual 31-9326
// p127), matched against the panel in two sessions while the values moved:
//   0x1270 freezer air (test 27)     0x12F1 drawer (test 32)
//   0x1271 freezer coil (test 28)    0x1275 fresh food coil (test 26)
// Also settled, named in HA's entity registry (no rename churn): 0x126F FF air
// outlet (test 24), 0x127D icemaker mold (36), 0x12F2 ice box (37), 0x1272
// ambient raw / 0x12AD the same reading filtered. The humidity sensor (test 40)
// is 0x1273 - see ERD_AMBIENT_HUMIDITY.
struct NamedProbe { uint16_t erd; const char* sub; const char* oid; const char* name;
                    const char* icon; };
static const NamedProbe NAMED_PROBES[] = {
  { 0x1270, "temp/freezer_thermistor", "freezer_thermistor",
    "Freezer Thermistor", "mdi:thermometer" },
  { 0x1271, "temp/freezer_evaporator", "freezer_evaporator",
    "Freezer Evaporator Temperature", "mdi:snowflake-thermometer" },
  { 0x1275, "temp/ff_evaporator", "ff_evaporator",
    "Fresh Food Evaporator Temperature", "mdi:snowflake-thermometer" },
  { 0x12F1, "temp/drawer_thermistor", "drawer_thermistor",
    "Convertible Drawer Thermistor", "mdi:thermometer-lines" },
};
static const size_t NAMED_PROBE_COUNT = sizeof(NAMED_PROBES)/sizeof(NAMED_PROBES[0]);
// Probes that are NOT temperatures - see rawProbe(). Defined here, above the
// first function, for the .ino prototype generator.
struct RawProbe { uint16_t erd; const char* sub; const char* oid; const char* name;
                  const char* unit; const char* icon; };
static const RawProbe RAW_PROBES[] = {
  { 0x12A0, "compressor/speed_level", "compressor_speed_level",
    "Compressor Speed (Hz)", nullptr, "mdi:speedometer" },
  { 0x12A9, "fan/ice_box_rpm", "ice_box_fan_speed",
    "Freezer Fan Speed", "rpm", "mdi:fan" },
  { 0x12AB, "fan/condenser_rpm", "condenser_fan_speed",
    "Condenser Fan Speed", "rpm", "mdi:fan" },
};
static const size_t RAW_PROBE_COUNT = sizeof(RAW_PROBES)/sizeof(RAW_PROBES[0]);
static const NamedProbe* namedProbe(uint16_t erd)
{
  for(size_t i = 0; i < NAMED_PROBE_COUNT; i++)
    if(NAMED_PROBES[i].erd == erd) return &NAMED_PROBES[i];
  return nullptr;
}

// Probes that are NOT temperatures, published as the raw int16. Names are GE's
// 2025 ones (Fridge/erdspec_ge_2025); topics and object ids keep the old
// guesses, so entity ids and history stay:
//   0x12A0  "Compressor Speed in Hz": 60..120, 0 = off (no unit declared: the
//           entity's statistics began without one)
//   0x12A9  "Freezer Evaporator Fan Actual RPM": 1500 / 1700 / 2000, 0 in defrost
//   0x12AB  "Condensor Fan Actual RPM": ~1190, runs with the compressor
static const RawProbe* rawProbe(uint16_t erd)
{
  for(size_t i = 0; i < RAW_PROBE_COUNT; i++)
    if(RAW_PROBES[i].erd == erd) return &RAW_PROBES[i];
  return nullptr;
}
static const uint8_t BLOCK_1297_FIELDS = 15;   // 30 bytes / 2
static const uint8_t BLOCK_1297_TEMPS  = 10;   // fields 0-9 keep their degF form
// Fields 10-12 are temperatures too (GE 2025: freezer grid lines "Extra High",
// "Super High", "Extreme High", degF x100; 3.69-38.33 F over 11-11..21). degF and
// the range check since 1.121.36 (11-20 review B-5); 13-14 stay unitless.
static const uint8_t BLOCK_1297_GRID   = 13;

// "Meat (29 degF)" - the drawer-mode label, formatted in ONE place: the discovery
// options, the status publish and the match on HA's command must stay
// byte-identical. The degree sign is a UTF-8 escape. out must hold >= 20 bytes.
static const char* drawerModeLabel(const DrawerMode& m, char* out, size_t n) {
  snprintf(out, n, "%s (%d\u00B0" "F)", m.label, (int)m.tempF);
  return out;
}
static size_t   probeIndex  = 0;
static uint32_t lastProbeMs = 0;
static int16_t  probeShadow[PROBE_COUNT];
static int16_t  blockShadow[BLOCK_1297_FIELDS];

// The slow diag lane: tracked ERDs the main board does NOT push.
static const uint16_t DIAG_POLL[] = {
  ERD_FILTER_TYPE, ERD_MODEL_INFO,           // static, NOT pushed: read until published once (1.121.49)
  0x128A,                                    // drawer open time (seconds), NOT pushed
  0x1285, 0x1289, 0x1287, 0x127B, 0x1286,    // the other doors' open times, NOT pushed
  0x0700,                                    // fridge board reset count, NOT pushed
  0x12AE,                                    // defrost clock (seconds), NOT pushed (1.121.27)
  ERD_FF_FAN_CONTROL, ERD_AMBIENT_HUMIDITY,  // fresh-food fan target, room humidity, NOT pushed (1.121.28)
};
static const size_t DIAG_COUNT = sizeof(DIAG_POLL) / sizeof(DIAG_POLL[0]);

// SERVICE VALUES (1.121.47). GE's own SmartHQ
// Service app reads these for THIS model (PVD28BYNIFS -> device profile
// DEVICE-MDArch-4D-DISP; Fridge/erdspec_smarthq_service/, from the catalog in
// github.com/doitaljosh/navybean-firmware). Names, byte positions, scales and
// value labels are GE's. The 1.121.47 ones were read once from 0xC0 on 12-31 17:44 and
// matched what HA already shows (fan RPMs, filter days / %, thermistors); the 11 added
// in 1.121.48 answered in the 12-24 full read and reported after the 01-01 flash.
// Only ERDs the bridge did not use yet; READS ONLY - the app's command rows
// (valves, compressor, heaters) are never sent. Three entries of the profile
// live on other boards (0x02 F021 / F023 ambient, 0xBF 6003 Wi-Fi state) and are
// left out: the bridge acts only on 0xC0, and 0x1272 / 0x1273 already give the
// kitchen temperature and humidity.
// The 2-byte FExx values hold the value in byte 0; byte 1 is not described by
// GE (it reads 00 / 01). Pushed ERDs (pushed = true) arrive by subscription and
// are never polled; the rest go round the SERVICE LANE, one read every
// SVC_POLL_MS. Each publishes on change only (temperatures by the same 1 F step
// as the probes, the two coils by the coil step, actual fan RPMs by SVC_RPM_STEP).
enum SvcKind : uint8_t {
  SVC_ENUM,   // byte 0 -> GE's label ("0=Off|1=On")
  SVC_U8,     // byte 0, plain number (% or a count)
  SVC_U16,    // bytes 0-1, big-endian
  SVC_RPM,    // bytes 0-1, actual fan RPM, SVC_RPM_STEP
  SVC_TEMP,   // bytes 0-1, int16 degF x100, TEMP_STEP_X100
  SVC_COIL,   // bytes 0-1, int16 degF x100, coil step + 32 F crossing
  SVC_FAN,    // 4 bytes: [0] control type (0 = PWM %, 1 = RPM), [2-3] target
  SVC_HEX,    // the whole value as hex text (an identifier), sent when it changes
};
struct SvcErd { uint16_t erd; uint8_t kind; bool pushed; const char* oid;
                const char* name; const char* labels; const char* unit; const char* icon; };
static const SvcErd SVC_ERDS[] = {
  // pushed by 0xC0 (ERD_PUSH_VS_POLL.md)
  { 0x123A, SVC_ENUM, true,  "demo_mode",          "Demo Mode", "0=Off|1=On", nullptr, "mdi:presentation" },
  { 0x12A5, SVC_U8,   true,  "filter_reset_count", "Filter Replace Indicator Resets", nullptr, nullptr, "mdi:counter" },
  { 0x12D5, SVC_ENUM, true,  "im_arm",             "IM (DR) Arm Position Sensor", "0=Not Full|1=Full", nullptr, "mdi:cup" },
  { 0x12D6, SVC_ENUM, true,  "im_rake",            "IM (DR) Rake Position Sensor", "0=Home|1=Not Home", nullptr, "mdi:rotate-right" },
  // 1.121.48: the rest of GE's 2025 dictionary for this
  // platform (sets common / md) that answers here. Enum labels not given by GE: raw numbers.
  { 0x1277, SVC_U8,   true,  "grid_block",         "Grid Block Number", nullptr, nullptr, "mdi:grid" },
  // Labels from GE's 2025 definitions (raw number until 1.121.52).
  { 0x1215, SVC_ENUM, true,  "filter_state",       "Water Filter State",
    "0=Good Filter|1=Replace|2=Expired Filter|3=Bypass Plug|4=Leak Detected|5=Error", nullptr, "mdi:air-filter" },
  { 0x12A7, SVC_HEX,  true,  "filter_id",          "Water Filter ID", nullptr, nullptr, "mdi:identifier" },
  // polled
  { 0x12A8, SVC_FAN,  false, "fz_evap_fan",        "FZ Evap Fan", nullptr, nullptr, "mdi:fan" },
  { 0x12AA, SVC_FAN,  false, "cond_fan",           "Condenser Fan", nullptr, nullptr, "mdi:fan" },
  { 0xFE98, SVC_FAN,  false, "icecab_fan",         "Ice Cabinet Fan", nullptr, nullptr, "mdi:fan" },
  { 0xFEBB, SVC_RPM,  false, "ff_evap_fan_rpm",    "FF Evap Fan Actual RPM", nullptr, "rpm", "mdi:fan" },
  { 0xFEBD, SVC_RPM,  false, "icecab_fan_rpm",     "Ice Cabinet Fan Actual RPM", nullptr, "rpm", "mdi:fan" },
  { 0xFEF7, SVC_RPM,  false, "cond_fan_rpm",       "Condenser Fan Actual RPM", nullptr, "rpm", "mdi:fan" },
  { 0xFEF8, SVC_RPM,  false, "fz_evap_fan_rpm",    "FZ Evap Fan Actual RPM", nullptr, "rpm", "mdi:fan" },
  { 0xFE87, SVC_TEMP, false, "im_therm",           "IM (DR) Thermistor", nullptr, "\u00B0F", "mdi:thermometer" },
  { 0xFECE, SVC_TEMP, false, "icebox_therm",       "Ice Box Thermistor", nullptr, "\u00B0F", "mdi:thermometer" },
  { 0xFEE9, SVC_TEMP, false, "conv_therm",         "Convertible Compartment Thermistor", nullptr, "\u00B0F", "mdi:thermometer" },
  { 0xFEED, SVC_TEMP, false, "ff1_therm",          "FF1 Thermistor", nullptr, "\u00B0F", "mdi:thermometer" },
  { 0xFEEE, SVC_TEMP, false, "fz_therm",           "FZ Thermistor", nullptr, "\u00B0F", "mdi:thermometer" },
  { 0xFEEA, SVC_COIL, false, "ff_evap_therm",      "FF Evap Thermistor", nullptr, "\u00B0F", "mdi:snowflake-thermometer" },
  { 0xFEEF, SVC_COIL, false, "fz_evap_therm",      "FZ Evap Thermistor", nullptr, "\u00B0F", "mdi:snowflake-thermometer" },
  { 0xFE69, SVC_ENUM, false, "disp_valve",         "Dispenser Water Valve", "0=Closed|1=Open", nullptr, "mdi:valve" },
  { 0xFE6A, SVC_ENUM, false, "isolation_valve",    "Isolation Valve", "0=Closed|1=Open", nullptr, "mdi:valve" },
  { 0xFE7A, SVC_ENUM, false, "im_valve",           "IM Water Valve", "0=Closed|1=Open", nullptr, "mdi:valve" },
  { 0xFE73, SVC_ENUM, false, "way_valve",          "3/4 Way Valve Position", "0=Home|1=A|2=B|3=C|4=D|5=E", nullptr, "mdi:valve" },
  { 0xFE85, SVC_ENUM, false, "cup_switch",         "Dispenser Cup Switch", "0=Not Pressed|1=Pressed", nullptr, "mdi:cup-water" },
  { 0xFE63, SVC_ENUM, false, "duct_door",          "Duct Door", "0=Closed|1=Open", nullptr, "mdi:door" },
  { 0xFE74, SVC_ENUM, false, "auger",              "Auger Motor", "0=Off|1=Crushed|2=Cubed", nullptr, "mdi:screw-machine-flat-top" },
  { 0xFE5B, SVC_ENUM, false, "im_rake_motor",      "IM (DR) Rake Motor Status", "0=Off|1=On|2=Homing", nullptr, "mdi:engine" },
  { 0xFE5C, SVC_ENUM, false, "im_mold_heater",     "IM (DR) Mold Heater", "0=Off|1=On", nullptr, "mdi:heating-coil" },
  { 0xFE6C, SVC_ENUM, false, "ff_defrost_heater",  "FF Defrost Heater", "0=Off|1=On", nullptr, "mdi:heating-coil" },
  { 0xFE6D, SVC_ENUM, false, "fz_defrost_heater",  "FZ Defrost Heater", "0=Off|1=On", nullptr, "mdi:heating-coil" },
  { 0xFE90, SVC_ENUM, false, "ff_defrost",         "FF Defrost", "0=Normal|1=Abnormal", nullptr, "mdi:snowflake-melt" },
  // 1.121.48. GE: 0xFE97.CD_DAMPER_STATUS,
  // "State", enum over bytes 0-1, but the catalog gives no labels: published as the raw
  // number. Not in GE's sensor list for this model, only in the platform's "md" set.
  // Read 00000100 on 12-24 (4 bytes).
  { 0xFE97, SVC_U16,  false, "cd_damper",          "CD Damper State (raw)", nullptr, nullptr, "mdi:valve" },
  // Fan speed levels: GE "... Speed Level", enum over bytes 0-1 of 4, no labels (read 0000 / 0004).
  { 0xFE9B, SVC_U16,  false, "ff_evap_fan_level",  "FF Evap Fan Speed Level (raw)", nullptr, nullptr, "mdi:fan" },
  { 0xFE9C, SVC_U16,  false, "fz_evap_fan_level",  "FZ Evap Fan Speed Level (raw)", nullptr, nullptr, "mdi:fan" },
  { 0xFE9D, SVC_U16,  false, "cond_fan_level",     "Condenser Fan Speed Level (raw)", nullptr, nullptr, "mdi:fan" },
  { 0xFE99, SVC_U16,  false, "icecab_fan_level",   "Ice Cabinet Fan Speed Level (raw)", nullptr, nullptr, "mdi:fan" },
  { 0xFE92, SVC_TEMP, false, "cd_adj_setpoint",    "Feature Pan Adjusted Setpoint", nullptr, "\u00B0F", "mdi:thermometer-lines" },
  { 0xFECB, SVC_U8,   false, "system_mode",        "System Mode (raw)", nullptr, nullptr, "mdi:cog" },
  { 0xFEFF, SVC_U8,   false, "service_mode_left",  "Mode Time Remaining", nullptr, "min", "mdi:timer-sand" },
  // GE's labels 8 / 9 are cut at 28 characters in the catalog; completed here.
  { 0xFE8B, SVC_ENUM, false, "sealed_state",       "Sealed System State",
    "0=Service Mode|1=On Delay At Power Up|2=Cooling System Off|3=Demo Mode|4=Starting Up|5=Defrost|"
    "6=Enhanced Sabbath|7=Demand Response|8=Minimum Compressor On/Off Time|9=Equalizing Pressure|"
    "10=Normal Cooling Operation|11=Normal Cooling Operation|12=Undefined", nullptr, "mdi:snowflake" },
  { 0xFE9E, SVC_ENUM, false, "comp_level",         "Compressor Speed Level",
    "0=Off|1=SuperLow|2=Low|3=Medium|4=High|5=SuperHigh|6=ServiceModeLow|7=ServiceModeMedium|8=ServiceModeHigh",
    nullptr, "mdi:speedometer" },
  { 0xFE8E, SVC_U16,  false, "sealed_on_min",      "Current Sealed System ON Time", nullptr, "min", "mdi:timer-outline" },
  { 0xFE88, SVC_U16,  false, "filter_days_used",   "Water Filter Calendar Time Used", nullptr, "d", "mdi:calendar" },
  { 0xFE89, SVC_U8,   false, "filter_vol_used",    "Water Filter Volume Used", nullptr, "%", "mdi:water-percent" },
  { 0xFE5A, SVC_U8,   false, "icebox_heater",      "Ice Box Heater", nullptr, "%", "mdi:heating-coil" },
  { 0xFE61, SVC_U8,   false, "did_heater",         "Door-In-Door Heater", nullptr, "%", "mdi:heating-coil" },
  { 0xFE62, SVC_U8,   false, "mullion_heater",     "Vertical Mullion Heater", nullptr, "%", "mdi:heating-coil" },
  { 0xFE6E, SVC_U8,   false, "cd_comp_heater",     "CD Compartment Heater", nullptr, "%", "mdi:heating-coil" },
  { 0xFE6F, SVC_U8,   false, "cd_damper_heater",   "CD Damper Heater", nullptr, "%", "mdi:heating-coil" },
  { 0xFE71, SVC_U8,   false, "im_filltube_heater", "IM (DR) Fill Tube Heater", nullptr, "%", "mdi:heating-coil" },
  { 0xFE77, SVC_U8,   false, "recess_heater",      "Recess Heater", nullptr, "%", "mdi:heating-coil" },
  { 0xFE78, SVC_U8,   false, "iceport_heater",     "Ice Port Heater", nullptr, "%", "mdi:heating-coil" },
  { 0xFE59, SVC_U8,   false, "cd_light",           "CD Light PWM", nullptr, "%", "mdi:lightbulb" },
  { 0xFE64, SVC_U8,   false, "fz_light",           "FZ Light PWM", nullptr, "%", "mdi:lightbulb" },
  { 0xFE67, SVC_U8,   false, "ff_light",           "FF Light PWM", nullptr, "%", "mdi:lightbulb" },
};
static const size_t SVC_COUNT = sizeof(SVC_ERDS) / sizeof(SVC_ERDS[0]);
// 50 polled entries, one read every 4 s: each comes round about every 3.3 min.
static const uint32_t SVC_POLL_MS  = 4000;
static const int16_t  SVC_RPM_STEP = 20;     // actual fan RPM jitters a few rpm per read
static int16_t  svcShadow[SVC_COUNT];        // last SENT value (raw / code / target)
static int16_t  svcShadow2[SVC_COUNT];       // SVC_FAN: last sent control type
static bool     svcPresent[SVC_COUNT];
static uint8_t  svcFail[SVC_COUNT];
static size_t   svcPollIndex = 0;

// CHANGE WATCH (1.121.28; Fridge/ERD_ID_PLAN.md). Pushed ERDs that nobody has
// named, or that have never been seen to move. Each change goes out as one
// line "ERD:len:HEX" on diag/erd_change, so HA's history times every change
// and no temporary logger is needed. The first value after boot is only
// remembered, never sent. Cost from the 5-day census: F130 about 46 changes a
// day, FC5C 16, 12F5 14; the rest moved 3 times or less in 5 days.
//   F130            flags: byte 0 bit 0 compressor, bit 2 bucket full, byte 1
//                   freezer target lowered to make ice; no other bit ever seen
//                   (12-21: 1,299 values checked)
//   (FC5C left this list in 1.121.36: it is the entity ERD_DISP_WATER, which
//   HA's flow sensor reads since 2026-11-21)
//   140C            counts AutoFills that ended with no water level change (F0737): 11 of 11
//                   steps in the 30 days to 01-01 came in the same second
//   E103, E105-E113 the fault log, 15 records [compressor run, board minute, code,
//                   count, ..]; HA decodes it (fridge_fault_log.yaml)
//   1298-129D       1298 / 129A count defrosts, 1299 the fresh-food abnormal ones
//                   (0 -> 1 on 12-16); the other three read 0
//   12F3-12FC       12F5 counts the fresh-food heater's minutes, 12F3 is the fresh-
//                   food abnormal-defrost flag (set 12-16 as 12F5 reached 28); the
//                   others read 0. 12F4 left this list in 1.121.30: it is the
//                   entity ERD_DEFROST_FF_HTR
//   1400 1401 1405 1406 1416, 125E 126B 126C 128D 12A4   constants, but for 1400
//                   (1 -> 2 on 11-13) and 12A4 (0 -> 1 between 11-06 and 12-24)
static const uint16_t WATCH_ERDS[] = {
  0xF130, 0x140C,
  0xE103, 0xE105, 0xE106, 0xE107, 0xE108, 0xE109, 0xE10A, 0xE10B,
  0xE10C, 0xE10D, 0xE10E, 0xE10F, 0xE110, 0xE111, 0xE112, 0xE113,
  0x1298, 0x1299, 0x129A, 0x129B, 0x129C, 0x129D,
  0x12F3, 0x12F5, 0x12F6, 0x12F7, 0x12F8, 0x12F9, 0x12FA, 0x12FB, 0x12FC,
  0x1400, 0x1401, 0x1405, 0x1406, 0x1416,
  0x125E, 0x126B, 0x126C, 0x128D, 0x12A4,
};
static const size_t WATCH_COUNT = sizeof(WATCH_ERDS) / sizeof(WATCH_ERDS[0]);
static uint32_t watchHash[WATCH_COUNT];     // FNV-1a of the last value seen
static bool     watchSeen[WATCH_COUNT];     // false until the first value after boot
static char     lastWatchLine[48] = "";     // "E106:16:" + 32 hex digits = 40 chars

// CORE_POLL: read ONCE at boot (pollBus PHASE 1). That sweep decides when
// discovery may run (sweepAttempted()). Every entry is pushed when it changes,
// so nothing re-reads them; the list also keeps them in erdIsTracked().
static const uint16_t CORE_POLL[] = {
  ERD_FF_ACTUAL, ERD_FZ_ACTUAL, ERD_ALERTS,
  ERD_INTERIOR_LT, ERD_RECESS_LT,
  ERD_ENERGY_WH,
};
static const size_t CORE_COUNT = sizeof(CORE_POLL) / sizeof(CORE_POLL[0]);

// ============================================================================
// STATE
// ============================================================================

static const int16_t UNSET16 = INT16_MIN;
static const int32_t UNSET32 = INT32_MIN;

// Last PUBLISHED value of each hand-decoded field - the publish-on-change gate.
struct Published {
  // measured, degF*100 - shadowed raw so publish-on-change stays exact
  int16_t ffActual = UNSET16, fzActual = UNSET16;
  int16_t drawerDisplay = UNSET16;  // 0x105E, the drawer's measured temperature
  int16_t drawerTarget = UNSET16;   // 0x1254: temperature of the selected mode
  int16_t ffSet  = UNSET16, fzSet  = UNSET16;
  int16_t interiorLight = -1;
  int16_t recessLight   = -1;
  int16_t coolingState  = -1;   // 0x1295 raw byte
  int16_t defrostStage  = -1;   // 0x12B2 raw byte
  int16_t defrostFzHtr  = -1;   // 0x12B3 on/off
  int16_t defrostFfHtr  = -1;   // 0x12F4 on/off
  int16_t dispWater     = -1;   // 0xFC5C on/off
  int16_t defrostAbnormal = -1; // 0x12B1 on/off
  int16_t iceRate       = -1;   // 0x12A6 on/off
  int16_t coolingSpeed  = -1;   // 0x1296 raw byte
  int16_t ffFanRpm      = -1;   // 0xFE9A target rpm
  int16_t humidity = UNSET16;   // 0x1273, percent x100
  int16_t drEnabled     = -1;   // 0x102A non-zero = DR window active
  int32_t energyWh = UNSET32;
  int16_t soundLevel = UNSET16;
};
static Published pub;

static char lastDrawerMode[24]   = "";
static char lastSerial[24]       = "";
static char lastFilterType[20]   = "";
static char lastDemandResponse[28] = "";
// The appliance's own list of which alerts it implements (alert/supported_mask).
static uint8_t alertMask[4]   = {0, 0, 0, 0};
static bool    alertMaskKnown = false;
// Set when the mask first arrives, cleared by loop() once it has re-run
// discovery. Never publish from the bus path - that cost an 8.1 s loop pass.
static bool    alertRediscoverPending = false;
static char lastAlertMask[40]      = "";
static char lastServiceMode[24]  = "";
static char lastModelInfo[112]     = "";   // sized like onModelInfo()'s buffer

static int16_t doorShadow[DOOR_COUNT];
static bool    doorPresent[DOOR_COUNT];

static int16_t onoffShadow[ONOFF_COUNT];
static bool    onoffPresent[ONOFF_COUNT];
static uint8_t onoffFail[ONOFF_COUNT];

static int16_t alertShadow[ALERT_COUNT];
static int16_t anyAlertShadow = -1;
static bool    alertsPresent = true;

// THE MQTT SOCKET, with a hard cap on how long a write may block.
// PubSubClient writes synchronously through Client::write(), and the core's
// NetworkClient::write() can block 10 s or more on a stalled socket (1 s select,
// 10 tries, the count reset on any progress). This subclass closes the socket
// once PUB_STALL_MS has passed instead. It covers every write: publishes, the
// keepalive ping, SUBSCRIBE and CONNECT.
// It also stamps every byte that ARRIVES (lastInboundMs). PubSubClient reads only
// through Client::read(), so that is the last time the broker provably answered;
// publish() returning true proves nothing (QoS 0 - lwIP merely took the bytes).
static uint32_t lastInboundMs = 0;
class BoundedWiFiClient : public WiFiClient {
 public:
  using WiFiClient::write;                                   // keep the other overloads visible
  size_t write(const uint8_t* buf, size_t size) override;   // defined after timedPublish()
  // No read() override for single bytes: the core's NetworkClient::read() calls
  // read(&data, 1), which lands in the override below (NetworkClient.cpp 370-372).
  int read(uint8_t* buf, size_t size) override {
    int n = WiFiClient::read(buf, size);
    if(n > 0) lastInboundMs = millis() ? millis() : 1;
    return n;
  }
};
static BoundedWiFiClient wifiClient;
static PubSubClient mqtt(wifiClient);
static GEA3         gea3;
// Hands the GEA3 library ONE received byte per gea3.loop() (1.121.43, 12-10 library
// audit W-1). The library's UART poll (arduino-tiny
// tiny_stream_uart.cpp 8-18) reads EVERY available byte in one go, but
// tiny_gea3_interface keeps only ONE finished frame and drops every byte that
// arrives while it waits (tiny_gea3_interface.c 136-138; cleared only after
// delivery, 410-416): two frames waiting at one poll = the second was lost. With
// available() capped at 1, a frame is delivered in the same gea3.loop() that
// completes it, before the next byte is read; the rest waits in the 1 KB UART
// buffer. GE's own fix, tiny-gea-api PR #8 (2024-12, unmerged), does the same with
// a ring buffer. The library calls only available(), read() and write(byte).
class GeaByteStream : public Stream {
 public:
  explicit GeaByteStream(HardwareSerial& port) : s(port) {}
  int available() override { return s.available() > 0 ? 1 : 0; }
  int read() override { return s.read(); }
  int peek() override { return s.peek(); }
  size_t write(uint8_t b) override { return s.write(b); }
  void flush() override { s.flush(); }
  using Print::write;
 private:
  HardwareSerial& s;
};
static GeaByteStream geaStream(Serial1);

// wifiHasIP and lastWifiOkMs are written by the WiFi event task and read
// by loop(). Without volatile the compiler may cache them in a register
// and never observe the change.
static volatile bool     wifiHasIP = false;
static volatile uint32_t lastWifiOkMs = 0;
static bool     discoveryDone = false, busAlive = false;
// True when boot discovery was SKIPPED because the broker already holds the
// retained configs for this firmware version.
static bool     discoverySkipped = false;
static bool     busBusy = false;
static uint32_t busBusyMs = 0;           // watchdog for a lost callback
static size_t   corePollIndex = 0;
static uint32_t lastPollMs = 0, lastMqttTryMs = 0, lastDiagMs = 0;
static uint32_t lastMqttOkMs = 0;
static uint8_t  wifiRung = 0;          // 0 none, 1 reconnect, 2 re-begin, 3 restart
// Read timeouts (and a lost request callback) / writes the board did not
// confirm, since boot. Published on change as diag/bus_errors and
// diag/writes_failed since 1.121.30 (they were counted and never reported).
static uint32_t busErrors = 0, writesFailed = 0;
// boot_count + reset_reason tell a REBOOT from a bare reconnect, which
// mqtt_reconnects counts. All publish on change only.
static uint16_t bootCount        = 0;      // persisted in NVS; ticks once per boot
static uint32_t mqttReconnects   = 0;      // RAM; successful reconnects since boot
static bool     mqttEverConnected = false; // so the first connect is not a reconnect
static char     resetReasonStr[32] = "";   // snapshot of resetReasonName() at boot ('TASK WATCHDOG - loop() wedged' = 29)
// raw_sniff frames are captured in the bus callback and published from loop()
// (never publish from the bus path - it cost an 8.1 s loop pass). loop() drains
// one per pass.
static const uint8_t  FRAMEQ_LEN  = 16;
// The largest GEA3 payload (248 B, tiny_gea_packet.h; sized for 255 B = 510 hex)
// plus the "seq SRC>DST:len:" prefix.
static const uint16_t FRAMEQ_TEXT = 560;
// 8,960 bytes, taken from the heap only while raw_sniff is ON (1.121.29; it was
// a static array before). loop() frees it once the capture is off and drained.
static char   (*frameQ)[FRAMEQ_TEXT] = nullptr;
static volatile uint8_t frameQHead = 0, frameQTail = 0;

// Decoded publications wait here. The receive callback must never publish -
// see the note above; it cost an 8.1 second loop pass.
// ms = when it arrived: loop() may apply it later, after a slow publish.
struct ErdQueueEntry { uint32_t ms; uint16_t erd; uint8_t size; uint8_t data[32]; };
// 192 since 1.121.28 (was 128): the change watch and three more pushed ERDs
// add 48 tracked ERDs to the boot-time dump of 233. Head and tail are uint8_t:
// keep <= 255.
static const uint8_t ERDQ_LEN = 192;
static ErdQueueEntry erdQ[ERDQ_LEN];
static volatile uint8_t erdQHead = 0, erdQTail = 0;
static uint32_t erdQOverflow = 0;            // publications lost to a full queue; loop() logs each rise
static uint32_t erdRxMs = 0;                 // arrival time of the value applyErd() is working on

static Preferences busPrefs;
// The window the Demand Response switch restores when turned ON. Persisted in
// NVS under "drwin" and refreshed from the bus whenever a non-zero pair is
// seen. Default 0x1216 = 18:00-22:00, which is what this appliance shipped
// with and what was asked for.
static uint16_t drWindowSaved = 0x1216;
// Our own address on the bus: 0xE4, the library default (GE host adapter).
static const uint8_t srcAddr = 0xE4;
// Every read and write goes to the main control board 0xC0: it answered OK for
// every ERD this bridge reads or writes, while 0x02, 0x03 and 0xBF answered NOT
// SUPPORTED to nearly all (raw captures 2026-10-17).
static const uint8_t MAIN_BOARD = 0xC0;
static bool     gea3Started = false;

// PubSubClient sends its keepalive PINGREQ only from inside mqtt.loop(), so a
// loop() blocked for a keepalive starves the ping. noteMqttServiced() logs any
// gap over MQTT_STALL_WARN_MS, so the cause is named when it happens.
static uint32_t lastMqttLoopMs = 0;
static uint32_t mqttConnectedAtMs = 0;   // last successful connect (Restart guard)
static const uint16_t MQTT_KEEPALIVE_S   = 120;   // also sizes the re-send window
static const uint32_t MQTT_STALL_WARN_MS = 60000;   // half the keepalive; log only

// ============================================================================
// WHERE DID IT WEDGE?  RTC-backed stage marker.
// ============================================================================
// A watchdog reset wipes RAM; RTC memory survives it. Every phase of loop()
// stamps a number here, so after a watchdog reset diag/last_stage names the
// phase that was running.
RTC_NOINIT_ATTR static uint32_t rtcStageMagic;
RTC_NOINIT_ATTR static uint32_t rtcStage;
RTC_NOINIT_ATTR static uint32_t rtcStageMs;
static const uint32_t RTC_STAGE_MAGIC = 0x5741AA55;

enum LoopStage : uint32_t {
  STAGE_IDLE = 0, STAGE_OTA, STAGE_MQTT_CONNECT, STAGE_MQTT_LOOP,
  STAGE_RAW_FLUSH, STAGE_ERD_APPLY, STAGE_REDISCOVER, STAGE_FRAME_DRAIN,
  STAGE_DEADMAN, STAGE_LOG_FLUSH, STAGE_DISCOVERY, STAGE_DIAG,
  STAGE_POLL_BUS, STAGE_BUS_LOOP, STAGE_SUPERVISOR, STAGE_REPUBLISH,
  STAGE_DIAG_TICK, STAGE_PUBLISH,
  STAGE_COUNT
};
// Unused stages (raw_flush, republish, deadman) stay in the list so every later
// number - and a value a previous firmware left in RTC memory - still decodes.
// "diag_flush" is diagFlush(); diagnostics() stamps "diag_tick"; a publish in
// progress stamps "mqtt_publish" plus the stage it was called from.
static const char* const STAGE_NAMES[STAGE_COUNT] = {
  "idle", "ota", "mqtt_connect", "mqtt_loop", "raw_flush", "erd_apply",
  "rediscover", "frame_drain", "deadman", "log_flush", "discovery",
  "diag_flush", "poll_bus", "bus_loop", "supervisor", "republish",
  "diag_tick", "mqtt_publish"
};

// The previous boot's stage must be copied out at the very top of setup(),
// before anything stamps a new one - otherwise it would report itself.
static char prevStageStr[64] = "n/a - cold boot";
static void snapshotPrevStage()
{
  uint32_t st     = rtcStage & 0xFF;
  uint32_t parent = (rtcStage >> 8) & 0xFF;     // set only by mqtt_publish
  if(rtcStageMagic == RTC_STAGE_MAGIC && (rtcStage >> 16) == 0 &&
     st < STAGE_COUNT && parent < STAGE_COUNT) {
    if(st == STAGE_PUBLISH)
      snprintf(prevStageStr, sizeof(prevStageStr), "%s in %s (at %lu ms)",
               STAGE_NAMES[st], STAGE_NAMES[parent], (unsigned long)rtcStageMs);
    else
      snprintf(prevStageStr, sizeof(prevStageStr), "%s (at %lu ms)",
               STAGE_NAMES[st], (unsigned long)rtcStageMs);
  }
  // Only now re-arm for this boot. rtcStageMs = 0 also stops the first
  // stage() call subtracting a previous-boot millis().
  rtcStageMagic = RTC_STAGE_MAGIC;
  rtcStage      = STAGE_IDLE;
  rtcStageMs    = 0;
}
// Takes uint32_t, not LoopStage: an .ino top-level function must take scalars
// (the prototype generator puts prototypes above the enum).
static inline void stage(uint32_t st)
{
  rtcStage = st;
  rtcStageMs = millis();
}

// Publish diagnostics fast right after boot, so a configuration that later
// wedges has still reported its numbers at least once.
static const uint32_t DIAG_BOOT_FAST_MS   = 5000;
static const uint32_t DIAG_BOOT_WINDOW_MS = 180000;
// True once the bus has answered a read. Until then a failed read says nothing
// about the ERD, only about the bus.
static bool     addrConfirmed = false;

// Absence is discovered, not declared. Every polled ERD earns its place.
static bool     corePresent[CORE_COUNT];
static uint8_t  coreFail[CORE_COUNT];
static bool     diagPresent[DIAG_COUNT];
static uint8_t  diagFail[DIAG_COUNT];
static bool     coreTried[CORE_COUNT];
// STARTING VALUES: one fresh subscribe makes the main board re-send every ERD it
// publishes (the subscribe dump), which refills every pushed entity.
static bool     startupDumpPending = true;   // ask for a fresh dump once MQTT + discovery are ready
// The one place that re-arms the starting values.
static void rearmStartupProbes()
{
  startupDumpPending = true;
}
static char     retiredList[200] = "";
static uint32_t bootMs = 0;

// Discovery waits until we know what this appliance actually has.
static const uint32_t DISCOVERY_GRACE_MS = 90000;
// The appliance's own limits (0x1201 / 0x1204) replace these as soon as they
// are published; the defaults are the same values, read off this fridge.
static int8_t   ffMin = 34, ffMax = 42, fzMin = -6, fzMax = 5;

static char     surveyVerdict[80] = "starting";
//  GEA3 subscription
static bool     subProven   = false;   // a push addressed to US arrived (logged once)
static bool     subArmed    = false;   // subscribed to every board in SUB_ADDRESSES
static uint32_t subArmedAtMs = 0;      // when it last subscribed (re-subscribe check)
// When the last publication ADDRESSED TO US arrived. The library listens
// promiscuously, so only this proves our own subscription works; diag/sub_ours
// publishes it as on/off, on change.
static uint32_t lastOurPushMs = 0;
static const uint32_t SUB_OURS_WINDOW_MS = 600000;   // 10 min with none = not ours

static uint16_t oneShotErd     = 0;      // fridge/cmd/erd_read target
static bool     oneShotPending = false;
// The erd_read answer, "ERD:size:hex" or "ERD:FAIL:why", written by the read
// callback and published by loop() (1.121.30: nothing publishes from the bus
// path any more). Empty = nothing waiting. 528 since 1.121.45 (was 176, which cut
// answers at 82 bytes): "E114:189:" plus 510 hex digits holds any ERD, so HA gets
// the board's whole 189-byte snapshot of a fault (Fridge/FLIGHT_RECORDER.md).
static char     oneShotLine[528] = "";

static bool     diagPending = true;
static uint8_t  diagStep = 0;   // diagFlush() item in progress
// Always arm through here, so a re-arm mid-sequence restarts from item 0
// and a new bus verdict is never skipped.
static inline void armDiag() { diagPending = true; diagStep = 0; }
static WiFiServer otaTcp(3233);        // TCP-stream OTA, ESPHome-style
static bool     otaTcpStarted = false;
static bool     otaActive   = false;   // suspend bus work during a flash
static size_t   diagPollIndex = 0;

// write queue  one in flight, per rule 5
struct PendingWrite { uint16_t erd; uint8_t bytes[4]; uint8_t len; };
static const size_t WRITEQ_LEN = 8;
static PendingWrite writeQueue[WRITEQ_LEN];
static size_t writeHead = 0, writeTail = 0;
static bool     writeInFlight = false;
static uint16_t lastWriteErd = 0;
static uint16_t readBackErd  = 0;   // re-read after a successful write

// Every LOG() goes into a ring buffer (no Serial since 1.121.43); logFlush()
// drains it to MQTT while log_stream is ON, and a full ring drops its oldest
// line. Publishing inline would re-enter through publishNum()'s own LOG call,
// so the ring decouples the two. The ESP-IDF log hook (idfLogHook) writes from
// other tasks too, so the ring is guarded by logMux.
static char     logRing[LOG_RING_LINES][LOG_LINE_MAX];
static uint8_t  logHead = 0, logTail = 0;
static portMUX_TYPE logMux = portMUX_INITIALIZER_UNLOCKED;
// OFF by default and never persisted: with it ON every "[PUB] fridge/..." value
// line is logged as well, tens of thousands of messages a day.
static bool     logStream = false;     // fridge/cmd/log_stream turns it on
static uint32_t otaPrepMs  = 0;        // when bus_off/OTA prep was armed
// Raw capture dead-man timer. Even a deliberate capture switches ITSELF off,
// so a script that dies between ON and OFF cannot leave the broker flooded.
static uint32_t rawSniffStartedMs = 0;
static const uint32_t RAW_SNIFF_MAX_MS = 300000;   // 5 minutes
static const uint32_t OTA_PREP_MS = 600000;   // revert if no update follows
// Called from the bus_off command and otaAbandon(), both above its definition;
// .ino prototype injection is not something to rely on, so declare it explicitly.
static void rebindBus();
static void publishLinkInfo();   // called after every (re)connect and from diagnostics(); defined further down
static bool     busHalted = false;      // fridge/cmd/bus_off - UART released
static bool     rawSniff  = false;     // fridge/cmd/raw_sniff - dump every frame

// prefix + text into the ring. A full ring drops its oldest line, never blocks.
static void logAppend(const char* prefix, const char* text)
{
  portENTER_CRITICAL(&logMux);
  uint8_t next = (uint8_t)((logHead + 1) % LOG_RING_LINES);
  if(next == logTail) logTail = (uint8_t)((logTail + 1) % LOG_RING_LINES);
  char* d = logRing[logHead];
  size_t p = strnlen(prefix, LOG_LINE_MAX - 1);
  memcpy(d, prefix, p);
  size_t t = strnlen(text, LOG_LINE_MAX - 1 - p);
  memcpy(d + p, text, t);
  d[p + t] = '\0';
  logHead = next;
  portEXIT_CRITICAL(&logMux);
}

static void logPrintf(const char* fmt, ...)
{
  char line[LOG_LINE_MAX];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  // Trim the trailing newline; MQTT lines do not need it.
  size_t n = strlen(line);
  while(n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
  if(!n) return;
  // Routine value lines only while log_stream is ON; "[PUB] STALL" and the other
  // "[PUB] " notices are events.
  if(!logStream && strncmp(line, "[PUB] fridge/", 13) == 0) return;
  // Uptime first, so a line sent late (after a drop) still lines up with the
  // Pi's ping log and HA's history.
  uint32_t ms = millis();
  char up[16];
  snprintf(up, sizeof(up), "%lu.%lus ", (unsigned long)(ms / 1000), (unsigned long)((ms % 1000) / 100));
  logAppend(up, line);
}

// ESP-IDF's own log lines - the WiFi driver, lwIP (not Arduino's log_e, which this build compiles out) - go
// into the same log. This core keeps only their ERRORS (CONFIG_LOG_MAXIMUM_LEVEL=1).
// esp_log_set_vprintf() is Espressif's documented hook. Since 1.121.43 the previous
// handler (vprintf to the UART0 console, which has no pin once Serial1 holds
// GPIO20/21) no longer gets a copy. It runs in whichever task
// logs, never in an interrupt (ESP_LOG is not ISR-safe; ISRs use esp_rom_printf,
// which bypasses it). The WiFi driver writes one line in up to three calls
// (prefix, text, newline), so the pieces are joined until the newline.
static char         idfLine[LOG_LINE_MAX];
static size_t       idfLen = 0;
static portMUX_TYPE idfMux = portMUX_INITIALIZER_UNLOCKED;
static int idfLogHook(const char* fmt, va_list ap)
{
  char part[LOG_LINE_MAX];
  int n = vsnprintf(part, sizeof(part), fmt, ap);
  if(n <= 0) return n;
  int r = n;
  if(n >= (int)sizeof(part)) n = sizeof(part) - 1;
  portENTER_CRITICAL(&idfMux);
  for(int i = 0; i < n; i++) {
    char c = part[i];
    if(c == '\r') continue;
    if(c == '\n' || idfLen >= sizeof(idfLine) - 1) {
      if(idfLen) { idfLine[idfLen] = '\0'; logAppend("[IDF] ", idfLine); }
      idfLen = 0;
      if(c == '\n') continue;
    }
    idfLine[idfLen++] = c;
  }
  portEXIT_CRITICAL(&idfMux);
  return r;
}

#define LOG(...) logPrintf(__VA_ARGS__)
#define LOGLN(s) logPrintf("%s\n", s)

// ============================================================================
// BEACON TIMEOUTS. The driver's WIFI_EVENT_STA_BEACON_TIMEOUT (missed beacons
// from the node), counted in the event task and logged from loop().
// RX WATCH, the WiFi sniffer that lived here from 1.121.17, was REMOVED in
// 1.121.41 as a test. Nothing read its
// counts since 1.121.29, and the driver read (Fridge/SNIFFER_SOURCE_READ.md)
// found it changes only the receive path, adding a callback per frame. 1.121.31
// removed it once (11-20) and MQTT dropped 41 s after boot in the then two-pass
// discovery burst; revert trigger in CHANGELOG V1.121.41. Last source with it:
// V1.121.40.
// ============================================================================
static volatile uint32_t beaconTimeouts = 0;
static void onBeaconTimeout(void*, esp_event_base_t, int32_t, void*)
{
  beaconTimeouts = beaconTimeouts + 1;
}



// Call immediately AFTER bridgeMqttService() (mqtt.loop()) in the main loop.
static void noteMqttServiced()
{
  uint32_t now = millis();
  if(lastMqttLoopMs) {
    uint32_t gap = now - lastMqttLoopMs;
    if(gap > MQTT_STALL_WARN_MS)
      LOG("[MQTT] loop starved %lu ms - keepalive at risk\n", (unsigned long)gap);
  }
  lastMqttLoopMs = now;
}

// ============================================================================
// PUBLISH  the on-change gate lives here and nowhere else
// ============================================================================

// Publishes return whether the message was HANDED TO the socket. A refused
// publish (not connected, or backing off) does not advance its shadow, so the
// value is retried on its next arrival. After PUB_FAIL_TRIGGER failures in a row
// the bridge backs off for PUB_BACKOFF_MS, so retries can never stack up past the
// task watchdog on a stalled socket.
// "true" is not delivery: QoS 0 has no broker acknowledgement, so a publish
// written into a silently stalled connection advances its shadow and is lost -
// see RE-SEND AFTER A DROP.
static const uint32_t PUB_BACKOFF_MS   = 3000;
static const uint8_t  PUB_FAIL_TRIGGER = 3;
static uint32_t pubBackoffMs = 0;    // millis() when the backoff started, 0 = none
static uint8_t  pubFailStreak = 0;
// Is the publish backoff still running? An expired one is cleared here. Until
// 1.121.35 only publishRaw() cleared it, so the re-send after a drop, the
// lost-state dump and a held presence OFF waited until some unrelated value
// changed (11-20 review A-M1).
static bool pubBackoffActive()
{
  if(pubBackoffMs && millis() - pubBackoffMs >= PUB_BACKOFF_MS) pubBackoffMs = 0;
  return pubBackoffMs != 0;
}

// ============================================================================
// THE MQTT LAYER - PubSubClient 2.8. Every MQTT call goes through these
// functions; nothing else touches `mqtt` directly.
//   bridgeMqttPublish()   the ONLY way to publish
//   bridgeMqttConnected() the ONLY connection test
//   bridgeMqttService()   keep the connection alive + run queued commands - main loop only
//   bridgeMqttAsk()       make the broker answer (discovery's proof of delivery)
// The library callback only copies commands into a queue; bridgeMqttService()
// runs them from loop(), never inside another publish.
// ============================================================================
struct BridgeCmd { char topic[96]; char body[48]; uint16_t len; };
static QueueHandle_t bridgeCmdQ = nullptr;
// 16 x 146 B = 2.3 KB. PubSubClient sends the PUBACK for each QoS 1 command as soon
// as our callback returns (PubSubClient.cpp 405-411), so one that does not fit is lost
// for good (11-20 review A-L3: 8 could be exceeded by a reconnect backlog).
static const UBaseType_t BRIDGE_CMDQ_LEN = 16;

static void bridgeMqttOnMessage(char* topic, byte* payload, unsigned int length)
{
  BridgeCmd m;
  snprintf(m.topic, sizeof(m.topic), "%s", topic);
  m.len = (uint16_t)(length < sizeof(m.body) - 1 ? length : sizeof(m.body) - 1);
  memcpy(m.body, payload, m.len);
  m.body[m.len] = '\0';
  if(!bridgeCmdQ || xQueueSend(bridgeCmdQ, &m, 0) != pdTRUE)
    LOG("[CMD] %s dropped - command queue full\n", m.topic);
}

static void bridgeMqttBegin()
{
  bridgeCmdQ = xQueueCreate(BRIDGE_CMDQ_LEN, sizeof(BridgeCmd));
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setBufferSize(1536);                 // discovery docs need headroom
  // Socket timeout 5 s: in PubSubClient 2.8 it bounds only the CONNACK wait and
  // the per-byte read wait - publishes are bounded by BoundedWiFiClient.
  // Keepalive 120 s: PubSubClient pings once nothing has arrived OR been sent for a
  // keepalive and gives up if nothing arrives within another. The broker accepts it (the
  // HA add-on sets no max_keepalive) and fires the Last Will after ~180 s silent.
  mqtt.setSocketTimeout(5);
  mqtt.setKeepAlive(MQTT_KEEPALIVE_S);
  mqtt.setCallback(bridgeMqttOnMessage);
}

static bool bridgeMqttConnected() { return mqtt.connected(); }
static int  bridgeMqttState()     { return mqtt.state(); }
// COMMANDS SURVIVE A DROP. Connect with cleanSession = false: the broker keeps
// this client's session - its subscription and any undelivered QoS 1 commands -
// across disconnects and re-sends them on reconnect (MQTT 3.1.1 rule
// MQTT-4.4.0-1 applies only to a kept session). fridge/cmd/# is subscribed at
// QoS 1 (PubSubClient acks each one, PubSubClient.cpp 402-412), and every
// discovery config with a command_topic carries "qos": 1.
// QoS 1 is "at least once": every command here SETS a value, so a repeat changes
// nothing - except Restart Bridge, which is guarded in onMqttMessage().
// Our own publishes stay QoS 0 (PubSubClient 2.8 cannot publish QoS 1).
static bool bridgeMqttConnect()
{
  return mqtt.connect(MQTT_CLIENT_ID, MQTT_USER, MQTT_PASSWORD,
                      TOPIC_AVAIL, 0, true, "offline", false);   // false = keep session
}
static bool bridgeMqttSubscribe(const char* filter) { return mqtt.subscribe(filter, 1); }
static bool bridgeMqttPublish(const char* topic, const char* payload, bool retained)
{
  return mqtt.publish(topic, payload, retained);
}
static void bridgeMqttDropSocket() { wifiClient.stop(); }
// An UNSUBSCRIBE for a topic we never subscribed: harmless, and always answered.
static bool bridgeMqttAsk() { return mqtt.unsubscribe("fridge/diag/discovery_sync"); }
static void bridgeMqttService()
{
  mqtt.loop();
  BridgeCmd m;
  // At most 8 per pass; the rest wait in the queue for the next pass.
  for(uint8_t i = 0; i < 8 && bridgeCmdQ && xQueueReceive(bridgeCmdQ, &m, 0) == pdTRUE; i++)
    onMqttMessage(m.topic, (byte*)m.body, m.len);
}

// MQTT OFF FOR THE WHOLE FLASH. A clean DISCONNECT goes to the broker (so the
// Last Will does not fire and HA does not flip every entity to unavailable),
// then the socket closes. Nothing is sent or received until the flash ends: a
// good flash reboots, a failed one clears otaActive and mqttConnect() reconnects.
// This deliberate disconnect is not a drop: trackMqttDrop() skips it and
// mqttConnect() does not count the reconnect.
static bool mqttPausedForFlash = false;
static void bridgeMqttPauseForFlash()
{
  if(mqttPausedForFlash) return;
  mqttPausedForFlash = true;
  if(!mqtt.connected()) return;
  armResend(millis());                  // used only if the flash fails (a good one reboots)
  mqtt.disconnect();                    // DISCONNECT packet, then the socket closes
  LOGLN("[OTA] MQTT disconnected for the flash");
}

// Every blocking publish goes through timedPublish() except the reboot path's
// "offline" (it restarts right after). Around the publish it:
//   1. stamps "mqtt_publish" (plus the calling stage) into RTC memory, so a
//      watchdog reset DURING a publish is named by diag/last_stage;
//   2. feeds the watchdog afterwards, so each publish gets its own 30 s;
//   3. closes the socket if the publish took PUB_STALL_MS or more, so every later
//      publish in the pass fails at once and mqttConnect() reconnects.
// wifiClient.stop(), not mqtt.disconnect(): disconnect() would WRITE onto the
// socket that just proved it cannot be written.
static const uint32_t PUB_STALL_MS = 4000;   // a healthy publish is < 50 ms
static uint32_t pubStalls = 0;               // diag/publish_stalls: writes blocked for PUB_STALL_MS
static uint32_t lastStallMs = 0;   // lets a drop be blamed on a stall

// PUBLISHES REFUSED WHILE MQTT WAS DOWN. Doors, switches and alerts are
// event-driven: the appliance says "closed" ONCE, so a refused publish is never
// asked for again (2026-09-26: a freezer door showed OPEN in HA for 75 min).
// Every refused publish is counted here; once MQTT is healthy, recoverLostState()
// asks the main board for a fresh subscribe dump, so HA gets the TRUE current
// state rather than a replay of old events.
static uint32_t pubLost   = 0;
static uint32_t pubLostMs = 0;
static inline void notePubLost() { pubLost++; pubLostMs = millis(); }

// RE-SEND AFTER A DROP. A publish written into a connection that had silently
// stalled is lost: publish() returned true, the shadow advanced, nothing re-sends
// it (HA history 2026-10-21: 60-132 s of such publishes before each keepalive
// drop). QoS 1 would keep each message until acknowledged; this is the bridge's
// equivalent for state values:
//   - publishRaw() keeps the LATEST value of each retained state topic (one slot
//     per topic);
//   - at a real drop, every slot published since two keepalives before the
//     broker's last reply (lastInboundMs) is re-sent after the reconnect. Two,
//     because PubSubClient pings after a keepalive of silence and gives up one
//     keepalive later, so the reply that last proved our writes can be that old.
// Re-sending a value the broker already had is harmless (retained, same value).
// Not a periodic republish: only after a drop or a flash that failed (nothing proves the
// last values before it arrived), at most 4 per loop pass and only while the socket has
// room, and a slot always holds its topic's latest value, so a re-send never overwrites
// a newer value.
// payload[72] since 1.121.29 (was 208): every value of this fridge fits but
// diag/last_drop (100+), which publishLinkInfo() sends again itself. A longer value is
// not kept (sentSkipped): on other fridges the model text can be (up to 99 characters).
struct SentValue { uint32_t ms; char topic[48]; char payload[72]; };  // ms 0 = empty
// One slot for EVERY state topic: 208 on 2027-01-01. With 48 (until 1.121.56) a boot or a
// fresh subscribe dump, which sends all of them, pushed most out again: a door or a
// temperature lost in a drop just then stayed wrong in HA until it changed. 29.8 KB of RAM
// (160 KB were free). More than 240 topics: raise it, and the uint8_t indexes with it.
static const uint8_t  SENT_SLOTS     = 240;
static const uint32_t SENT_WINDOW_MS = 2UL * MQTT_KEEPALIVE_S * 1000UL;
static SentValue sentRing[SENT_SLOTS];
static uint32_t  sentSkipped = 0;      // too long for a slot - not re-sendable (logged)
static uint32_t  sentEvicted = 0;      // pushed out while still inside the window (logged)
static bool      resendPending = false;
static uint32_t  resendFrom = 0, resendBefore = 0;   // millis window [from, before)
static uint8_t   resendIdx = 0;
static uint32_t  resendTotal = 0;      // values re-sent since boot

static void rememberSent(const char* topic, const char* payload)
{
  if(strlen(topic) >= sizeof(sentRing[0].topic) ||
     strlen(payload) >= sizeof(sentRing[0].payload)) {
    // Too long to keep. Forget any OLDER value of this topic as well, or a re-send
    // after a drop puts that stale value back over this one (11-20: the 100+
    // character last_drop line was overwritten on the broker by "none since boot").
    for(int i = 0; i < SENT_SLOTS; i++)
      if(sentRing[i].ms && strcmp(sentRing[i].topic, topic) == 0) sentRing[i].ms = 0;
    sentSkipped++;
    return;
  }
  uint32_t now = millis() ? millis() : 1;
  int match = -1, empty = -1, oldest = -1;
  for(int i = 0; i < SENT_SLOTS; i++) {
    if(!sentRing[i].ms) { if(empty < 0) empty = i; continue; }
    if(strcmp(sentRing[i].topic, topic) == 0) { match = i; break; }
    if(oldest < 0 || now - sentRing[i].ms > now - sentRing[oldest].ms) oldest = i;
  }
  int i = match >= 0 ? match : empty >= 0 ? empty : oldest;
  if(match < 0 && empty < 0 && now - sentRing[i].ms < SENT_WINDOW_MS) sentEvicted++;
  if(match < 0) snprintf(sentRing[i].topic, sizeof(sentRing[i].topic), "%s", topic);
  // A re-send passes the slot's own buffer back in: nothing to copy then.
  if(payload != sentRing[i].payload)
    snprintf(sentRing[i].payload, sizeof(sentRing[i].payload), "%s", payload);
  sentRing[i].ms = now;
}

// Index, not a SentValue&: an .ino top-level function must take scalars only
// (Arduino injects its prototype above the struct definition).
static bool inResendWindow(int i)
{
  const SentValue& v = sentRing[i];
  return v.ms && (int32_t)(v.ms - resendFrom) >= 0 && (int32_t)(v.ms - resendBefore) < 0;
}

// Called from trackMqttDrop() at the moment a real drop is seen.
static void armResend(uint32_t dropMs)
{
  // lastInboundMs is always set by then: a drop needs a connection, and the
  // CONNACK arrived through BoundedWiFiClient::read().
  uint32_t from = lastInboundMs - SENT_WINDOW_MS;
  // A re-send cut short by another drop keeps its earlier start.
  if(resendPending && (int32_t)(from - resendFrom) > 0) from = resendFrom;
  resendFrom    = from;
  resendBefore  = dropMs;
  resendIdx     = 0;
  resendPending = true;
}


static bool timedPublish(const char* topic, const char* payload, bool retained)
{
  uint32_t savedStage = rtcStage, savedMs = rtcStageMs;
  uint32_t t0 = millis();
  rtcStage   = STAGE_PUBLISH | ((savedStage & 0xFF) << 8);
  rtcStageMs = t0;
  bool ok = bridgeMqttPublish(topic, payload, retained);
  uint32_t took = millis() - t0;
  esp_task_wdt_reset();
  rtcStage = savedStage; rtcStageMs = savedMs;
  if(took >= PUB_STALL_MS) {
    // BoundedWiFiClient::write() counts a write it gave up on; count the rest here.
    if(!lastStallMs || (int32_t)(lastStallMs - t0) < 0) {
      pubStalls++;
      lastStallMs = millis() ? millis() : 1;
    }
    LOG("[PUB] STALL %lu ms on %s - socket closed, will reconnect\n",
        (unsigned long)took, topic);
    return false;
  }
  return ok;
}

// The write cap - see BoundedWiFiClient above. Same send(MSG_DONTWAIT) +
// select() pattern as the core's NetworkClient::write(), with one deadline for
// the whole write instead of 1 s per attempt with the count reset on progress.
size_t BoundedWiFiClient::write(const uint8_t* buf, size_t size)
{
  int sock = fd();
  if(!buf || !size || !_connected || sock < 0) return 0;
  size_t sent = 0;
  uint32_t t0 = millis();
  while(sent < size) {
    int r = send(sock, buf + sent, size - sent, MSG_DONTWAIT);
    if(r > 0) { sent += (size_t)r; continue; }
    if(r < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {   // a real socket error
      stop();
      return sent;
    }
    if(millis() - t0 >= PUB_STALL_MS) {   // stalled: the decision timedPublish() makes
      pubStalls++;                         // any packet, not only a publish (1.121.55)
      lastStallMs = millis() ? millis() : 1;
      stop();
      return sent;
    }
    fd_set ws;
    FD_ZERO(&ws);
    FD_SET(sock, &ws);
    struct timeval tv = { 0, 50000 };     // wait for room in 50 ms slices
    select(sock + 1, nullptr, &ws, nullptr, &tv);
    esp_task_wdt_reset();
  }
  return sent;
}

static bool publishRaw(const char* topic, const char* payload)
{
  if(!bridgeMqttConnected()) { notePubLost(); return false; }   // never blocks
  uint32_t now = millis();
  if(pubBackoffMs) {
    if(now - pubBackoffMs < PUB_BACKOFF_MS) { notePubLost(); return false; }
    pubBackoffMs = 0;                       // expired - allow a probe attempt
  }
  bool ok = timedPublish(topic, payload, true);   // retained, always
  if(ok) { pubFailStreak = 0; rememberSent(topic, payload); }
  else if(notePubLost(), ++pubFailStreak >= PUB_FAIL_TRIGGER) {
    pubFailStreak = 0;
    pubBackoffMs  = now ? now : 1;           // 0 is the "no backoff" sentinel
  }
  return ok;
}

static bool publishNum(const char* sub, int32_t value, int32_t& shadow)
{
  if(value == shadow) return false;
  char t[96], p[16];
  snprintf(t, sizeof(t), "%s/%s", TOPIC_ROOT, sub);
  snprintf(p, sizeof(p), "%ld", (long)value);
  if(!publishRaw(t, p)) return false;   // undelivered - retry on next arrival
  shadow = value;
  LOG("[PUB] %s = %s\n", t, p);
  return true;
}

static bool publishNum16(const char* sub, int16_t value, int16_t& shadow)
{
  int32_t sh = shadow;
  bool sent = publishNum(sub, value, sh);
  shadow = (int16_t)sh;
  return sent;
}

// Generic "raw integer is the value x100" publisher: shadows the RAW value so
// publish-on-change stays exact, and renders two decimals. publishTemp100() is
// a thin wrapper for temperatures.
static bool publishScaled100(const char* sub, int16_t raw, int16_t& shadow)
{
  if(raw == shadow) return false;
  char t[96], p[16];
  snprintf(t, sizeof(t), "%s/%s", TOPIC_ROOT, sub);
  // The sign is printed explicitly: "%d.%02d" with raw / 100 would print -0.50 as
  // "0.50" (C division truncates -50 / 100 to 0).
  int mag = raw < 0 ? -(int)raw : (int)raw;
  snprintf(p, sizeof(p), "%s%d.%02d", raw < 0 ? "-" : "", mag / 100, mag % 100);
  if(!publishRaw(t, p)) return false;
  shadow = raw;
  LOG("[PUB] %s = %s\n", t, p);
  return true;
}

static bool publishTemp100(const char* sub, int16_t raw, int16_t& shadow)
{
  return publishScaled100(sub, raw, shadow);
}

// TEMPERATURE STEP (to cut MQTT traffic). The thermistors and the controller's temperature
// values (every probe ERD and the 0x1297 block) go out only when they have moved
// TEMP_STEP_X100 or more from the value last SENT. The first value after boot
// (shadow UNSET16) always goes out; nothing is sent on a timer. Measured over
// 10-30..31: 2,399 messages a day, not the 1,320 the replay estimated; 1,757 on
// 11-01..02 after the coil step (MQTT_FIX_PLAN.md). The defrost watch reads every
// coil value before this gate.
static const int16_t TEMP_STEP_X100 = 100;   // 1.00 F
static bool publishTempStep(const char* sub, int16_t raw, int16_t& shadow)
{
  if(shadow != UNSET16 && abs((int)raw - (int)shadow) < TEMP_STEP_X100) return false;
  return publishScaled100(sub, raw, shadow);
}

// COIL STEP. The two coils swing
// ~26 F a cycle and are read about once a minute, so the 1 F step still sent
// nearly every reading (1,065 a day on 10-31). They go out after a 3 F move, AND
// whenever they cross 32 F either way: HA's "FF evaporator last above freezing"
// trigger (above 32) and its Defrosting mode need every crossing. A 40 h replay
// of a plain 3 F step showed HA 23 of 59 crossings and two gaps over 6 h, which
// would have fired the false "evaporator icing" alert; with the 32 F rule, 59 of
// 59. Replay: coils ~1,120 -> ~550 messages a day.
static const int16_t COIL_STEP_X100   = 300;    // 3.00 F
static const int16_t COIL_FREEZE_X100 = 3200;   // 32.00 F
static bool publishCoilStep(const char* sub, int16_t raw, int16_t& shadow)
{
  bool crossed = shadow != UNSET16 && ((shadow > COIL_FREEZE_X100) != (raw > COIL_FREEZE_X100));
  if(shadow != UNSET16 && !crossed && abs((int)raw - (int)shadow) < COIL_STEP_X100) return false;
  return publishScaled100(sub, raw, shadow);
}

static bool publishBool(const char* sub, bool value, int16_t& shadow)
{
  int16_t v = value ? 1 : 0;
  if(v == shadow) return false;
  char t[96];
  snprintf(t, sizeof(t), "%s/%s", TOPIC_ROOT, sub);
  if(!publishRaw(t, value ? "ON" : "OFF")) return false;
  shadow = v;
  LOG("[PUB] %s = %s\n", t, value ? "ON" : "OFF");
  return true;
}

static bool publishText(const char* sub, const char* value, char* shadow, size_t shadowSize)
{
  // Compare only what the shadow CAN hold: a value longer than its shadow would
  // otherwise never match and republish on every call. Size every shadow for
  // its whole value.
  char fit[256];
  snprintf(fit, shadowSize < sizeof(fit) ? shadowSize : sizeof(fit), "%s", value);
  if(strcmp(fit, shadow) == 0) return false;
  char t[96];
  snprintf(t, sizeof(t), "%s/%s", TOPIC_ROOT, sub);
  if(!publishRaw(t, value)) return false;
  snprintf(shadow, shadowSize, "%s", value);
  LOG("[PUB] %s = %s\n", t, value);
  return true;
}

// ============================================================================
// HA DISCOVERY
// ============================================================================

// disc() takes plain scalar parameters, not an options struct: the .ino prototype
// generator puts prototypes above the file's own types.
// NO expire_after on any entity: its timer resets only when a message arrives, so
// on a publish-on-change bridge it would mark healthy, unchanging values
// unavailable. A dead bridge is covered by the Last Will (~180 s at keepalive 120).
//
// DISCOVERY GOES OUT ONE CONFIG AT A TIME (1.121.54). It is ~210 retained configs,
// ~108 KB. Until then it was one blocking burst (4 configs, 40 ms, 4 more): on a slow
// link the 5.7 KB send buffer stayed full for PUB_STALL_MS, the socket was closed, and
// the next connect started the burst over (01-01: 4 drops in a row, 135 of 210 stored).
// Now loop() calls discoveryStep(), which
//   1. sends ONE config per DISC_STEP_MS, and only when the socket has room: lwIP
//      reports "writable" from TCP_SNDLOWAT = 2,873 free bytes and the largest config
//      packet is ~1,200, so the write cannot block;
//   2. after every DISC_ACK_EVERY configs asks the broker for an answer and waits for it
//      (bridgeMqttAsk(): the broker handles packets in order, so its UNSUBACK means the
//      configs before it arrived);
//   3. after a drop continues from the last answered point, not from the start.
// The version stamp ("discver") is stored only after the last answer. discoveryWalk()
// lists every config in a FIXED order: an entity that is left out still takes its number
// (discSkip()), so a number means the same config in every walk.
// What counts as the answer is any byte from the broker after the question; a command
// arriving in that moment would do too. It only matters if the link then drops.
static const uint32_t DISC_STEP_MS   = 150;   // 210 configs in ~32 s + the answers
static const uint8_t  DISC_ACK_EVERY = 20;
static const uint8_t  DISC_MAX_TRIES = 5;     // drops in a row with nothing confirmed
static bool     discRunning   = false;
static bool     discAllSent   = false;  // every config is out, the last answer is not in
static bool     discMaskKnown = false;  // the alert mask was known when this pass began
static uint16_t discNext      = 0;      // the next config to send
static uint16_t discConfirmed = 0;      // configs before this one reached the broker
static uint16_t discCall      = 0;      // position in the current walk
static bool     discMaySend   = false;  // this walk has not sent its one config yet
static uint8_t  discSinceAck  = 0;
static uint32_t discAskedMs   = 0;      // waiting for the broker since (0 = not waiting)
static uint32_t discStepMs    = 0;
static uint16_t discBad       = 0;      // configs that could not be built (logged)
static uint8_t  discTries     = 0;
static uint16_t discTryMark   = 0;

static bool discTurn()                  // is this the config to send in this walk?
{
  return discCall++ == discNext && discMaySend;
}
static void discSkip()                  // an entity left out keeps its number
{
  if(discCall++ == discNext) discNext++;
}

// TRANSMIT POWER OPTIONS - here so discovery builds the select from them (1.121.42,
// 12-08 review R-3); the rest of RADIO CONTROLS is further down.
struct TxOpt { const char* label; int8_t qdbm; };            // qdbm = 0.25 dBm units
// Full = 80 qdBm = 20 dBm, the top of esp_wifi_set_max_tx_power()'s table
// (esp_wifi.h: [80, 84] -> 80). Until 1.121.36 "Full" was whatever the radio read
// at the first check after boot. After a BROWNOUT reset this core
// (CONFIG_ESP_PHY_REDUCE_TX_POWER=y) starts the radio at reduced power, so on
// 12-06 that reduced value was taken as "Full" and 15 dBm then read back as
// "Full (default)" (12-08: three sets logged ESP_OK, the select never moved).
static const TxOpt TX_OPTS[] = {
  { "Full (default)", 80 },
  { "15 dBm",  60 },
  { "11 dBm",  44 },
  { "8.5 dBm", 34 },
};
static const size_t TX_OPT_COUNT = sizeof(TX_OPTS) / sizeof(TX_OPTS[0]);

static void disc(const char* component,
                 const char* objectId,
                 const char* name,
                 const char* stateSub,
                 const char* deviceClass = nullptr,
                 const char* unit        = nullptr,
                 const char* stateClass  = nullptr,
                 const char* category    = nullptr,
                 const char* icon        = nullptr,
                 const char* cmdObjectId = nullptr,
                 const char* options     = nullptr,
                 int         minValue    = 0,
                 int         maxValue    = 0)
{
  if(!discTurn()) return;
  discMaySend = false;
  JsonDocument doc;
  char stateTopic[96], uniqueId[64], cmdTopic[96];
  snprintf(uniqueId, sizeof(uniqueId), "%s_%s", DEVICE_IDENTIFIER, objectId);

  doc["name"]                  = name;
  doc["unique_id"]             = uniqueId;
  // No "object_id": HA 2026.10 ignores it - a NEW entity's id comes from device +
  // entity name. Existing entity ids live in the registry and do not change.
  // stateSub nullptr = no state topic (buttons have no state).
  if(stateSub) {
    snprintf(stateTopic, sizeof(stateTopic), "%s/%s", TOPIC_ROOT, stateSub);
    doc["state_topic"]         = stateTopic;
  }
  doc["availability_topic"]    = TOPIC_AVAIL;
  doc["payload_available"]     = "online";
  doc["payload_not_available"] = "offline";

  if(deviceClass) doc["device_class"]        = deviceClass;
  if(unit)        doc["unit_of_measurement"] = unit;
  if(stateClass)  doc["state_class"]         = stateClass;
  if(category)    doc["entity_category"]     = category;
  if(icon)        doc["icon"]                = icon;

  if(cmdObjectId) {
    snprintf(cmdTopic, sizeof(cmdTopic), "%s/%s", TOPIC_CMD, cmdObjectId);
    doc["command_topic"] = cmdTopic;
    doc["qos"]           = 1;   // HA sends commands at QoS 1
  }
  if(options) {
    JsonDocument opts;
    if(deserializeJson(opts, options)) {          // 1.121.42 (12-08 review F7)
      LOG("[DISC] bad options for %s - skipped\n", objectId);
      discBad++; discNext++;
      return;
    }
    doc["options"] = opts;
  }
  if(maxValue > minValue) {
    doc["min"]  = minValue;
    doc["max"]  = maxValue;
    doc["step"] = 1;
  }

  JsonObject dev = doc["device"].to<JsonObject>();
  dev["identifiers"]  = DEVICE_IDENTIFIER;
  dev["name"]         = DEVICE_NAME;
  dev["manufacturer"] = DEVICE_MANUFACTURER;
  dev["model"]        = DEVICE_MODEL;
  dev["sw_version"]   = DEVICE_SW_VERSION;

  char cfg[176];
  snprintf(cfg, sizeof(cfg), "homeassistant/%s/%s/%s/config",
           component, DEVICE_IDENTIFIER, objectId);

  char buf[1024];
  size_t n = serializeJson(doc, buf, sizeof(buf));
  // doc.overflowed(): ArduinoJson silently dropped members (heap exhausted, slot
  // limit or string too long; 1.121.42, 12-08 review F7) - such a config must not
  // count as delivered. A truncated output fills the buffer (n == sizeof(buf)).
  if(doc.overflowed() || n >= sizeof(buf) - 1) {
    LOG("[DISC] OVERFLOW %s - skipped\n", objectId);   // ArduinoJson is silent
    // Counted, so the pass is not recorded as complete.
    discBad++; discNext++;
    return;
  }
  if(timedPublish(cfg, buf, true)) { discNext++; discSinceAck++; }   // else: again next step
}

// An empty retained payload on a config topic is how Home Assistant is told to
// DROP an entity. Skipping a disc() call only stops it being re-declared - the
// entity Home Assistant already has stays until this runs.
static void discRemove(const char* component, const char* objectId)
{
  if(!discTurn()) return;
  discMaySend = false;
  char cfg[176];
  snprintf(cfg, sizeof(cfg), "homeassistant/%s/%s/%s/config",
           component, DEVICE_IDENTIFIER, objectId);
  if(timedPublish(cfg, "", true)) { discNext++; discSinceAck++; }
}

// RETIRING AN ENTITY: drop its disc() call AND add one discRemove() line in
// discoveryWalk() for the versions that follow; remove that line once the
// broker no longer holds the config. Never reuse a retired object id
// (CHANGELOG.md, "Retired object ids") - HA may still hold its statistics.

// The whole list, in order. Sends at most ONE config per call, the one numbered
// discNext - see DISCOVERY GOES OUT ONE CONFIG AT A TIME.
static void discoveryWalk()
{
  discCall    = 0;
  discMaySend = true;

  // Compartment temperatures 0x105C fresh food / 0x105D freezer, degF x100: the
  // board's own compartment temperature, DISPLAY-GRADE (smoothed like the panel).
  // Fast changes show on the raw thermistors (0x126F FF air outlet, 0x1270 freezer
  // air). The setpoints are a different pair, 0x1202 / 0x1205.
  disc("sensor", "fresh_food_display", "Fresh Food Temperature",
       "temp/fresh_food_actual", "temperature", "\u00B0F", "measurement");
  disc("sensor", "freezer_display", "Freezer Temperature", "temp/freezer_actual",
       "temperature", "\u00B0F", "measurement");

  //  setpoints: writable numbers 
  disc("number", "fresh_food_setpoint", "Fresh Food Setpoint",
       "setpoint/fresh_food", "temperature", "\u00B0F", nullptr, nullptr,
       "mdi:thermometer", "fresh_food_setpoint", nullptr, ffMin, ffMax);
  disc("number", "freezer_setpoint", "Freezer Setpoint",
       "setpoint/freezer", "temperature", "\u00B0F", nullptr, nullptr,
       "mdi:snowflake", "freezer_setpoint", nullptr, fzMin, fzMax);
  // No drawer setpoint: the drawer has four mode buttons, not a temperature (see
  // drawer_mode below).
  // Counters and status: table-driven, so discovery cannot drift from the decoder.
  for(size_t i = 0; i < COUNTER_COUNT; i++) {
    // The door alarm delay is a CONTROL: a writable number pointed at 0x1258. The
    // defrost clock pair is not a running total (11-20 review B-3): 0x12AE resets
    // every defrost (measurement) and 0x12AF is a setting, 4320 (no state class).
    // Every other row is a monotonic total (total_increasing).
    if(COUNTER_ERDS[i].erd == ERD_DOOR_ALARM_DELAY) {
      disc("number", COUNTER_ERDS[i].oid, COUNTER_ERDS[i].name, COUNTER_ERDS[i].sub,
           nullptr, COUNTER_ERDS[i].unit, nullptr, nullptr, COUNTER_ERDS[i].icon,
           "door_alarm_min", nullptr, DOOR_ALARM_MIN_MIN, DOOR_ALARM_MAX_MIN);
      continue;
    }
    const char* sc = "total_increasing";
    if(COUNTER_ERDS[i].erd == 0x12AE) sc = "measurement";
    if(COUNTER_ERDS[i].erd == 0x12AF) sc = nullptr;
    disc("sensor", COUNTER_ERDS[i].oid, COUNTER_ERDS[i].name, COUNTER_ERDS[i].sub,
         nullptr, COUNTER_ERDS[i].unit, sc,
         "diagnostic", COUNTER_ERDS[i].icon);
  }

  // The cooling mode byte: 0 off, 1 fresh food (both coils), 2 freezer only - see
  // ERD_COOLING_STATE. Kept raw because the entity's history is keyed on it.
  // No state class on this, Defrost Stage and Grid Cooling Speed: they are codes,
  // and mean/min/max of codes means nothing (11-20 review B-4; since 1.121.36).
  disc("sensor", "cooling_state", "Grid Cooling Mode", "info/cooling_state",
       nullptr, nullptr, nullptr, nullptr, "mdi:snowflake-thermometer");
  disc("sensor", "drawer_target", "Drawer Target Temperature", "drawer/target",
       "temperature", "\u00B0F", nullptr, nullptr, "mdi:target");

  //  doors 
  for(size_t i = 0; i < DOOR_COUNT; i++) {
    if(!doorPresent[i]) { discSkip(); continue; }
    disc("binary_sensor", DOOR_ERDS[i].oid, DOOR_ERDS[i].name,
         DOOR_ERDS[i].sub, "door");
  }

  //  on/off controls and read-only flags 
  for(size_t i = 0; i < ONOFF_COUNT; i++) {
    if(!onoffPresent[i]) { discSkip(); continue; }
    const OnOffErd& e = ONOFF_ERDS[i];
    if(e.writable) {
      disc("switch", e.oid, e.name, e.sub, nullptr, nullptr, nullptr,
           nullptr, e.icon, e.oid);
    }
    else {
      disc("binary_sensor", e.oid, e.name, e.sub, nullptr, nullptr,
           nullptr, nullptr, e.icon);
    }
  }

  // The ice maker switch comes from ONOFF_ERDS. Ice Bucket Full is bit 6 of the
  // alert bitfield 0x122E (ALERT_BITS); 0x1007 is not supported here.

  // Drawer mode options are BUILT FROM DRAWER_MODES - one source of truth.
  char drawerOpts[96];
  {
    int o = snprintf(drawerOpts, sizeof(drawerOpts), "[");
    for(size_t i = 0; i < DRAWER_MODE_COUNT && o > 0 && o < (int)sizeof(drawerOpts); i++) {
      char lbl[24]; drawerModeLabel(DRAWER_MODES[i], lbl, sizeof(lbl));
      o += snprintf(drawerOpts + o, sizeof(drawerOpts) - o, "%s\"%s\"",
                    i ? "," : "", lbl);
    }
    if(o > 0 && o < (int)sizeof(drawerOpts))
      snprintf(drawerOpts + o, sizeof(drawerOpts) - o, "]");
  }
  disc("select", "drawer_mode", "Convertible Drawer Mode", "drawer/mode",
       nullptr, nullptr, nullptr, nullptr, "mdi:dresser", "drawer_mode",
       drawerOpts);

  //  interior light 
  disc("number", "interior_light", "Interior Light", "light/interior",
       nullptr, "%", nullptr, nullptr, "mdi:lightbulb", "interior_light",
       nullptr, 0, 100);
  // Recess/dispenser light brightness. Reads 0x129F, writes 0x129E. Both ways
  // of lighting the lamp need it above 0 - steady (Recess Light, 0x1255/0x1256)
  // and on approach (0x1224/0x1225).
  disc("number", "recess_brightness", "Recess Light Brightness", "light/recess",
       nullptr, "%", nullptr, nullptr, "mdi:led-on", "recess_brightness",
       nullptr, 0, 100);

  // Filters: Order / Replace Water Filter come from the 0x122E alert bits, the type
  // from 0x1019, volume from 0x126E (0x12A3 "used" is not decoded), age from 0x126D. The documented
  // filter-detail ERDs (0x1009, 0x101C and the rest) are absent here, except 0x1237
  // (GE 2025: percent and days left), not used - see publishFilterDaysLeft().
  // 0x1041 "Water Filter Reset Request" is live and writable - do NOT write it: it
  // tells the fridge a new filter was fitted.

  //  energy 
  disc("sensor", "energy", "Cumulative Energy", "energy",
       "energy", "Wh", "total_increasing");

  // No fault entities here: the fault log (0xE103-0xE113) goes out through
  // the change watch and HA decodes it (packages/fridge_fault_log.yaml).

  //  alerts 
  disc("binary_sensor", "any_alert", "Any Alert", "alert/any", "problem");
  for(size_t i = 0; i < ALERT_COUNT; i++) {
    if(!alertsPresent) { discSkip(); continue; }
    // The mask is the appliance's own list of the alerts it implements. It
    // arrives over the bus, so the first pass after boot declares every alert;
    // onAlerts() re-runs discovery when it lands, and unsupported alerts are
    // DELETED (an empty retained config), not just skipped.
    if(alertMaskKnown &&
       !(alertMask[ALERT_BITS[i].idx] & (1 << ALERT_BITS[i].bit))) {
      discRemove("binary_sensor", ALERT_BITS[i].oid);
      continue;
    }
    // Alarms are device_class "problem"; notifications that report a normal state
    // (ice bucket full, temp met, freezer door opened) are plain On/Off - see
    // alertIsState().
    bool fault = !alertIsState(ALERT_BITS[i].oid);
    disc("binary_sensor", ALERT_BITS[i].oid, ALERT_BITS[i].name,
         ALERT_BITS[i].sub, fault ? "problem" : nullptr);
  }

  //  appliance info 
  disc("sensor", "serial", "Serial Number", "info/serial",
       nullptr, nullptr, nullptr, "diagnostic", "mdi:identifier");
  // Sound level is a CONTROL, not a read-only sensor - 0x0902 is writable.
  disc("number", "sound_level", "Sound Level", "info/sound_level",
       nullptr, nullptr, nullptr, nullptr, "mdi:volume-high", "sound_level",
       nullptr, 0, 2);
  // "Water Filter Life Remaining" is the min() of the volume and time percentages:
  // the filter expires on whichever runs out first (GE 31-9326: six months OR
  // 170 gallons).
  disc("sensor", "filter_life_pct", "Water Filter Life Remaining", "filter/life_pct",
       nullptr, "%", "measurement", nullptr, "mdi:water-check");
  disc("sensor", "filter_days_left", "Water Filter Days Remaining",
       "filter/days_left", nullptr, "d", "measurement", nullptr,
       "mdi:calendar-clock");
  disc("sensor", "filter_age_days", "Water Filter Age", "filter/age_days",
       "duration", "d", "measurement", nullptr, "mdi:calendar-clock");
  disc("sensor", "water_total_gal", "Filtered Water Total", "water/total_gal",
       "water", "gal", "total_increasing", nullptr, "mdi:water");
  // The last ice maker refill - see ERD_ICE_VALVE. No device class on the size:
  // HA allows only running totals for "volume" and "water".
  disc("sensor", "ice_refill_oz", "Ice Refill Size", "ice/refill_oz",
       nullptr, "oz", "measurement", nullptr, "mdi:cup-water");
  disc("sensor", "ice_refill_s", "Ice Refill Time", "ice/refill_s",
       "duration", "s", "measurement", nullptr, "mdi:timer-outline");
  disc("sensor", "filter_volume_pct", "Water Filter Volume Remaining",
       "filter/volume_pct", nullptr, "%", "measurement", nullptr,
       "mdi:water-percent");
  disc("sensor", "filter_type", "Water Filter Type", "filter/type",
       nullptr, nullptr, nullptr, "diagnostic", "mdi:filter");
  disc("sensor", "demand_response", "Demand Response", "info/demand_response",
       nullptr, nullptr, nullptr, "diagnostic", "mdi:transmission-tower");

  //  diagnostics 
  disc("sensor", "detected_bus", "Detected Bus", "diag/bus",
       nullptr, nullptr, nullptr, "diagnostic");
  disc("sensor", "firmware_version", "Firmware Version", "diag/version",
       nullptr, nullptr, nullptr, "diagnostic");
  // The FRIDGE's own restarts and powered time (not the bridge's).
  disc("sensor", "fridge_powered_hours", "Fridge Powered Hours", "appliance/powered_hours",
       "duration", "h", "total_increasing", "diagnostic", "mdi:clock-outline");
  disc("sensor", "fridge_reset_reason", "Fridge Last Reset Reason", "appliance/reset_reason",
       nullptr, nullptr, nullptr, "diagnostic", "mdi:restart-alert");
  // Buttons: no state topic (diag/uptime was declared here and never published).
  disc("button", "reboot", "Restart Bridge", nullptr,
       nullptr, nullptr, nullptr, "diagnostic", "mdi:restart", "reboot");
  // Whether the main board is publishing TO US: ON = a publication addressed to
  // this bridge in the last 10 minutes.
  disc("binary_sensor", "sub_ours", "Bridge Subscription Active", "diag/sub_ours",
       "connectivity", nullptr, nullptr, "diagnostic");
  disc("button", "rediscover", "Re-send Discovery", nullptr,
       nullptr, nullptr, nullptr, "diagnostic", "mdi:refresh", "rediscover");

  // How the bridge is running.
  disc("sensor", "bridge_log", "Bridge Log", "log",
       nullptr, nullptr, nullptr, "diagnostic", "mdi:text-box-outline");
  disc("sensor", "alert_supported_mask", "Supported Alert Mask",
       "alert/supported_mask", nullptr, nullptr, nullptr, "diagnostic",
       "mdi:bitcoin");
  // Unidentified sensor candidates. Named by ERD number ONLY - they get real
  // names once the overnight history proves what they are, not before.
  {
    char obj[32], nm[48], sub[32];
    for(size_t i = 0; i < PROBE_COUNT; i++) {
      if(PROBE_ERDS[i] == 0x1297) continue;          // handled below
      snprintf(obj, sizeof(obj), "probe_%04x", (unsigned)PROBE_ERDS[i]);
      snprintf(sub, sizeof(sub), "probe/%04X",   (unsigned)PROBE_ERDS[i]);
      // 0x1272 / 0x12AD are the AMBIENT thermistors (they agree to 0.3 degF and
      // nothing else is within 30 degF of them). Everything else stays
      // "Probe 0x____" until something proves what it is.
      const RawProbe* rp = rawProbe(PROBE_ERDS[i]);   // not temperatures
      if(rp) {
        disc("sensor", rp->oid, rp->name, rp->sub,
             nullptr, rp->unit, "measurement", nullptr, rp->icon);
        continue;
      }
      const NamedProbe* np = namedProbe(PROBE_ERDS[i]);
      if(np) {
        disc("sensor", np->oid, np->name, np->sub,
             "temperature", "\u00B0F", "measurement", nullptr, np->icon);
        continue;
      }
      bool ambient = (PROBE_ERDS[i] == 0x1272 || PROBE_ERDS[i] == 0x12AD);
      if(ambient) {
        snprintf(nm, sizeof(nm), "Ambient Temperature%s",
                 PROBE_ERDS[i] == 0x12AD ? " (2)" : "");
      }
      else {
        snprintf(nm, sizeof(nm), "Probe 0x%04X", (unsigned)PROBE_ERDS[i]);
      }
      // 0x1292 "Freezer Shift" / 0x12B6 "Fresh Food Shift" are OFFSETS in degF,
      // not temperatures: no device_class, or HA would add 32 F converting to C
      // (11-20 review B-5). The unit stays, so the statistics are unchanged.
      bool shift = (PROBE_ERDS[i] == 0x1292 || PROBE_ERDS[i] == 0x12B6);
      disc("sensor", obj, nm, sub, shift ? nullptr : "temperature", "\u00B0F", "measurement",
           ambient ? nullptr : "diagnostic",
           ambient ? "mdi:home-thermometer" : "mdi:help-circle-outline");
    }
    for(uint8_t i = 0; i < BLOCK_1297_FIELDS; i++) {
      snprintf(obj, sizeof(obj), "probe_1297_%u", (unsigned)i);
      snprintf(nm,  sizeof(nm),  "Probe 0x1297 field %u", (unsigned)i);
      snprintf(sub, sizeof(sub), "probe/1297_%u", (unsigned)i);
      // Fields 0-12: GE's grid lines, degF (see BLOCK_1297_GRID). 13-14: no unit.
      bool temp = i < BLOCK_1297_GRID;
      disc("sensor", obj, nm, sub, temp ? "temperature" : nullptr,
           temp ? "\u00B0F" : nullptr, "measurement",
           "diagnostic", "mdi:help-circle-outline");
    }
  }

  // 0x105E = the drawer's compartment temperature, display-grade like 0x105C /
  // 0x105D (it lags a mode change by about an hour). The raw drawer thermistor is
  // 0x12F1.
  disc("sensor", "drawer_display", "Convertible Drawer Temperature",
       "temp/drawer_display", "temperature", "\u00B0F", "measurement");
  // 0x102A, GE's "Defrost Delay" (see ERD_DR_WINDOW). ON restores the remembered
  // window, OFF writes 0000. Pairs with the read-only window sensor below. Names
  // = GE's since 1.121.36 (HA's registry already showed them); object ids and
  // topics keep "dr" so entity ids and history stay (11-20 review B-7).
  disc("switch", "dr_enable", "Defrost Delay", "info/dr_enabled",
       nullptr, nullptr, nullptr, nullptr, "mdi:transmission-tower", "dr_enable");
  disc("sensor", "dr_window", "Defrost Delay Window", "info/dr_window",
       nullptr, nullptr, nullptr, nullptr, "mdi:clock-time-four-outline");
  disc("sensor", "service_mode", "Service Mode", "info/service_mode",
       nullptr, nullptr, nullptr, "diagnostic", "mdi:wrench-clock");
  disc("sensor", "model_info", "Refrigerator Model Info", "info/model",
       nullptr, nullptr, nullptr, "diagnostic", "mdi:fridge-outline");
  // SERVICE VALUES (1.121.47; SVC_ERDS). Names start "Service " so a new entity
  // id cannot collide with an existing one; object ids start "svc_" (none on the
  // "Retired object ids" list in Fridge/CHANGELOG.md). Labels are plain text
  // sensors, not device_class enum (an unlisted code would make HA reject it).
  for(size_t i = 0; i < SVC_COUNT; i++) {
    const SvcErd& s = SVC_ERDS[i];
    char oid[48], nm[72], sub[48];
    if(s.kind == SVC_FAN) {
      snprintf(oid, sizeof(oid), "svc_%s_type", s.oid);
      snprintf(nm, sizeof(nm), "Service %s Control Type", s.name);
      snprintf(sub, sizeof(sub), "svc/%s_type", s.oid);
      disc("sensor", oid, nm, sub, nullptr, nullptr, nullptr, "diagnostic", s.icon);
      snprintf(oid, sizeof(oid), "svc_%s_target", s.oid);
      snprintf(nm, sizeof(nm), "Service %s Target", s.name);
      snprintf(sub, sizeof(sub), "svc/%s_target", s.oid);
      disc("sensor", oid, nm, sub, nullptr, nullptr, "measurement", "diagnostic", s.icon);
      continue;
    }
    snprintf(oid, sizeof(oid), "svc_%s", s.oid);
    snprintf(nm, sizeof(nm), "Service %s", s.name);
    snprintf(sub, sizeof(sub), "svc/%s", s.oid);
    bool temp = (s.kind == SVC_TEMP || s.kind == SVC_COIL);
    bool num  = (s.kind != SVC_ENUM && s.kind != SVC_HEX);
    disc("sensor", oid, nm, sub, temp ? "temperature" : nullptr, s.unit,
         num ? "measurement" : nullptr, "diagnostic", s.icon);
  }
  disc("sensor", "ip_address", "IP Address", "diag/ip",
       nullptr, nullptr, nullptr, "diagnostic", "mdi:ip-network");
  // reset_reason is a string; boot_count and mqtt_reconnects are plain counters -
  // no device_class / state_class (an invalid pair makes HA reject the config).
  disc("sensor", "reset_reason", "Bridge Reset Reason", "diag/reset_reason",
       nullptr, nullptr, nullptr, "diagnostic", "mdi:restart-alert");
  disc("sensor", "boot_count", "Bridge Boot Count", "diag/boot_count",
       nullptr, nullptr, nullptr, "diagnostic", "mdi:counter");
  disc("sensor", "mqtt_reconnects", "Bridge MQTT Reconnects", "diag/mqtt_reconnects",
       nullptr, nullptr, nullptr, "diagnostic", "mdi:lan-connect");
  // The loop() phase running at the last watchdog reset (RTC stage marker).
  disc("sensor", "last_stage", "Stage Before Last Reset", "diag/last_stage",
       nullptr, nullptr, nullptr, "diagnostic", "mdi:flag-checkered");
  // "Bridge Degraded Mode" (1.121.32) went with the boot-loop guard in 1.121.33;
  // its deleting discRemove went in 1.121.43 (broker clean). Never reuse the id.
  // WiFi signal, published only when it moves 5 dB. publish_stalls counts
  // writes that hit PUB_STALL_MS and had their socket closed (since boot).
  disc("sensor", "rssi", "Bridge WiFi Signal", "diag/rssi",
       "signal_strength", "dBm", "measurement", "diagnostic", "mdi:wifi");
  disc("sensor", "publish_stalls", "Bridge Publish Stalls", "diag/publish_stalls",
       nullptr, nullptr, nullptr, "diagnostic", "mdi:timer-alert");
  // last_drop: one line per drop (why, RSSI, how long the broker was silent, how
  // long offline, which node). wifi_ap: "<BSSID> ch <n>, <width in use>".
  disc("sensor", "last_drop", "Bridge Last Drop", "diag/last_drop",
       nullptr, nullptr, nullptr, "diagnostic", "mdi:lan-disconnect");
  disc("sensor", "wifi_disconnects", "Bridge WiFi Disconnects", "diag/wifi_disconnects",
       nullptr, nullptr, nullptr, "diagnostic", "mdi:wifi-off");
  disc("sensor", "wifi_ap", "Bridge WiFi Access Point", "diag/wifi_ap",
       nullptr, nullptr, nullptr, "diagnostic", "mdi:access-point-network");
  // (The discRemove lines for drop_timing and stall_probe, retired in 1.121.18,
  // went in 1.121.30: the broker held neither config on 11-14.)
  // Bus read timeouts and writes the board did not confirm, since boot.
  disc("sensor", "bus_errors", "Bridge Bus Errors", "diag/bus_errors",
       nullptr, nullptr, nullptr, "diagnostic", "mdi:alert-circle-outline");
  disc("sensor", "writes_failed", "Bridge Failed Writes", "diag/writes_failed",
       nullptr, nullptr, nullptr, "diagnostic", "mdi:alert-circle-outline");
  // Radio control ("config" category). TX power is the saved option (NVS, 1.121.37)
  // and is read back from the radio. The power-save SWITCH went in 1.121.32: WiFi modem
  // sleep is off at every boot with no override, and the switch
  // could turn it on. Its deleting discRemove went in 1.121.43 (broker clean);
  // never reuse the id.
  // The chip's own temperature sensor (1.121.38).
  disc("sensor", "chip_temp", "Bridge Chip Temperature", "diag/chip_temp",
       "temperature", "\u00B0F", "measurement", "diagnostic", "mdi:chip");
  // The radio's max TX power, read back (1.121.37): the select shows only listed
  // options, this shows any value - e.g. a reduced cap after a brownout. It is the
  // configured maximum, not the power of each frame: "(max)" since 1.121.43, was
  // "(actual)" (same object id, so the entity id and history stay).
  disc("sensor", "wifi_tx_dbm", "Bridge WiFi Transmit Power (max)", "diag/wifi_tx_dbm",
       "signal_strength", "dBm", "measurement", "diagnostic", "mdi:signal-cellular-2");
  // Options BUILT FROM TX_OPTS (1.121.42): wifiTxLabel() publishes those labels,
  // and HA's select rejects one it does not list.
  char txOpts[96];
  {
    int o = snprintf(txOpts, sizeof(txOpts), "[");
    for(size_t i = 0; i < TX_OPT_COUNT && o > 0 && o < (int)sizeof(txOpts); i++)
      o += snprintf(txOpts + o, sizeof(txOpts) - o, "%s\"%s\"", i ? "," : "", TX_OPTS[i].label);
    if(o > 0 && o < (int)sizeof(txOpts))
      snprintf(txOpts + o, sizeof(txOpts) - o, "]");
  }
  disc("select", "wifi_tx_power", "Bridge WiFi Transmit Power", "diag/wifi_tx_power",
       nullptr, nullptr, nullptr, "config", "mdi:signal-cellular-2", "wifi_tx_power",
       txOpts);

  // DEFROST WATCH results (see defrostSample()): each coil's peak and which coils
  // took part, one publish per heated defrost, so the history is a log.
  // REMOVED in 1.121.32: the
  // bridge's heater-time estimates and its "defrost seen" flag. HA times the
  // board's own heater flags (sensor.fridge_last_defrost). Their deleting
  // discRemove lines went in 1.121.43 (broker and HA clean, checked 12-10); never
  // reuse the ids fz_defrost_heater_min, ff_defrost_heater_min, defrost_active,
  // water_used_2min (CHANGELOG.md, "Retired object ids").
  disc("sensor", "fz_defrost_peak", "Freezer Defrost Peak", "defrost/fz_peak",
       "temperature", "\u00B0F", "measurement", nullptr, "mdi:thermometer-high");
  disc("sensor", "ff_defrost_peak", "Fresh Food Defrost Peak", "defrost/ff_peak",
       "temperature", "\u00B0F", "measurement", nullptr, "mdi:thermometer-high");
  disc("sensor", "defrost_kind", "Last Defrost Type", "defrost/kind",
       nullptr, nullptr, nullptr, nullptr, "mdi:snowflake-melt");
  // One number per finished defrost - the HA defrost report keys on it changing.
  // No state class: it is an id.
  disc("sensor", "defrost_seq", "Defrost Event Number", "defrost/seq",
       nullptr, nullptr, nullptr, "diagnostic", "mdi:counter");
  // The board's own view (0x12B2 / 0x12B3, pushed; 1.121.26). Stage is raw,
  // like Cooling State: 0 none, 1-2 when the defrost clock reaches its target
  // (see the ERD comment above), 3 heating, 4 heater off, 5 compressor on with
  // fans held, back to 0 when the fans return.
  disc("sensor", "defrost_stage", "Defrost Stage", "defrost/stage",
       nullptr, nullptr, nullptr, nullptr, "mdi:snowflake-melt");
  disc("binary_sensor", "fz_defrost_heater_on", "Freezer Defrost Heater", "defrost/fz_heater_on",
       "running", nullptr, nullptr, nullptr, "mdi:heating-coil");
  // 1.121.30 - see ERD_DEFROST_FF_HTR and ERD_DISP_WATER.
  disc("binary_sensor", "ff_defrost_heater_on", "Fresh Food Defrost Heater", "defrost/ff_heater_on",
       "running", nullptr, nullptr, nullptr, "mdi:heating-coil");
  disc("binary_sensor", "dispenser_water_on", "Dispenser Water Running", "dispenser/water_on",
       "running", nullptr, nullptr, nullptr, "mdi:water");
  // 1.121.28 - see ERD_DEFROST_ABNORMAL. Cooling speed is raw: 0 Off, 1 Low,
  // 2 Mid, 3 High, 4 PullDown.
  disc("binary_sensor", "defrost_abnormal", "Freezer Abnormal Defrost", "defrost/abnormal",
       "problem", nullptr, nullptr, nullptr, "mdi:alert-circle-outline");
  disc("binary_sensor", "ice_rate_active", "Freezer Ice Rate Active", "ice/rate_active",
       nullptr, nullptr, nullptr, nullptr, "mdi:cube-outline");
  disc("sensor", "cooling_speed", "Grid Cooling Speed", "info/cooling_speed",
       nullptr, nullptr, nullptr, nullptr, "mdi:speedometer");
  disc("sensor", "ff_fan_target", "Fresh Food Fan Target Speed", "fan/ff_target_rpm",
       nullptr, "rpm", "measurement", nullptr, "mdi:fan");
  disc("sensor", "ambient_humidity", "Ambient Humidity", "ambient/humidity",
       "humidity", "%", "measurement");
  // One line per change of an unnamed ERD - see CHANGE WATCH. Text, no state
  // class: HA keeps its history, not statistics.
  disc("sensor", "erd_change", "Unnamed ERD Change", "diag/erd_change",
       nullptr, nullptr, nullptr, "diagnostic", "mdi:file-search-outline");

  // Bridge memory in KiB. The object ids differ from the retired heap_min /
  // heap_max_block on purpose: never reuse a retired id.
  disc("sensor", "heap_free_kib", "Bridge Free Memory", "diag/heap_free_kib",
       "data_size", "KiB", "measurement", "diagnostic", "mdi:memory");
  disc("sensor", "heap_low_kib", "Bridge Lowest Free Memory", "diag/heap_low_kib",
       "data_size", "KiB", "measurement", "diagnostic", "mdi:memory");
  disc("sensor", "heap_block_kib", "Bridge Largest Free Block", "diag/heap_block_kib",
       "data_size", "KiB", "measurement", "diagnostic", "mdi:memory");

}

// Room for a whole config in the send buffer? See (1) above.
static bool mqttHasRoom()
{
  int sock = wifiClient.fd();
  if(sock < 0) return false;
  fd_set ws;
  FD_ZERO(&ws);
  FD_SET(sock, &ws);
  struct timeval tv = { 0, 0 };
  return select(sock + 1, nullptr, &ws, nullptr, &tv) > 0;
}

static void discoveryStart()
{
  discRunning   = true;
  discAllSent   = false;
  discNext      = discConfirmed = discTryMark = 0;
  discSinceAck  = discTries = 0;
  discAskedMs   = 0;
  discBad       = 0;
  discMaskKnown = alertMaskKnown;
  if(alertMaskKnown) alertRediscoverPending = false;   // this pass already uses the mask
  LOGLN("[DISC] sending the configs, one at a time");
}

// Every (re)connect calls this: whatever was sent after the last answer may be lost.
static void discoveryResume()
{
  if(!discRunning) return;
  discTries    = discConfirmed > discTryMark ? 0 : discTries + 1;
  discTryMark  = discConfirmed;
  discNext     = discConfirmed;
  discSinceAck = 0;
  discAskedMs  = 0;
  discAllSent  = false;
  if(discTries >= DISC_MAX_TRIES) {                    // no progress: do not loop on it
    discRunning   = false;
    discoveryDone = true;
    LOG("[DISC] stuck at config %u - will run again next boot\n", (unsigned)discNext);
    return;
  }
  LOG("[DISC] continuing from config %u\n", (unsigned)discNext);
}

static void discoveryStep()
{
  if(!discRunning || !bridgeMqttConnected()) return;
  if(discAskedMs) {
    // No timeout here: a dead link ends in the MQTT keepalive, then discoveryResume().
    if((int32_t)(lastInboundMs - discAskedMs) <= 0) return;
    discAskedMs   = 0;
    discConfirmed = discNext;
    if(discAllSent) {
      discRunning   = false;
      discoveryDone = true;
      LOG("[DISC] all %u configs confirmed by the broker\n", (unsigned)discConfirmed);
      // Stored only when the alert mask was known from the start (else the pass that
      // alertRediscoverPending starts stores it) and every config could be built.
      if(discMaskKnown && !discBad) busPrefs.putString("discver", DEVICE_SW_VERSION);
      else if(discBad) LOG("[DISC] %u configs skipped - will run again next boot\n", (unsigned)discBad);
      LOG("[DISC] retired ERDs: %s\n", retiredList[0] ? retiredList : "(none)");
      return;
    }
  }
  uint32_t now = millis();
  if(now - discStepMs < DISC_STEP_MS || !mqttHasRoom()) return;
  discStepMs = now;
  if(discAllSent || discSinceAck >= DISC_ACK_EVERY) {
    if(bridgeMqttAsk()) { discAskedMs = now ? now : 1; discSinceAck = 0; }
    return;
  }
  discoveryWalk();
  discAllSent = discNext >= discCall;
}

// ============================================================================
// BUS  survey, read, write
// ============================================================================

//  write queue

static void enqueueWrite(uint16_t erd, const uint8_t* bytes, uint8_t len)
{
  // A slot holds 4 bytes; erd_write can parse up to 8, so longer writes are refused.
  if(len > sizeof(writeQueue[0].bytes)) {
    LOG("[WRITE] 0x%04X refused - %u bytes, the limit is %u\n", (unsigned)erd,
        (unsigned)len, (unsigned)sizeof(writeQueue[0].bytes));
    return;
  }
  size_t next = (writeTail + 1) % WRITEQ_LEN;
  if(next == writeHead) {
    LOGLN("[WRITE] queue full - dropped");
    return;
  }
  writeQueue[writeTail].erd = erd;
  writeQueue[writeTail].len = len;
  memcpy(writeQueue[writeTail].bytes, bytes, len);
  writeTail = next;
}

// The ERD that CONFIRMS a write: for a request/status pair, the status ERD (the
// request idles at 0x7F / 0xFF once consumed, so reading it back confirms
// nothing). Same-ERD controls read back themselves.
static uint16_t statusErdFor(uint16_t writeErd)
{
  if(writeErd == ERD_FF_SETPOINT_REQ)      return ERD_FF_SETPOINT;
  if(writeErd == ERD_FZ_SETPOINT_REQ)      return ERD_FZ_SETPOINT;
  if(writeErd == ERD_DRAWER_SELECT_REQ)    return ERD_DRAWER_SELECT;
  if(writeErd == ERD_INTERIOR_LT_REQ)      return ERD_INTERIOR_LT;
  if(writeErd == ERD_RECESS_LT_REQ)        return ERD_RECESS_LT;
  if(writeErd == ERD_SOUND_LEVEL_REQ)      return ERD_SOUND_LEVEL;
  if(writeErd == ERD_DOOR_ALARM_DELAY_REQ) return ERD_DOOR_ALARM_DELAY;
  for(size_t i = 0; i < ONOFF_COUNT; i++)          // turbo cool/freeze, presence,
    if(ONOFF_ERDS[i].wErd == writeErd)              // door alarm, steady recess light,
      return ONOFF_ERDS[i].erd;                     // ice maker, approach light, night snack
  return writeErd;
}

static void onWriteDoneCommon(bool ok)
{
  writeInFlight = false;
  busBusy = false;
  if(ok) {
    // Confirm what the appliance actually took - it may clamp, ignore or reject -
    // by reading the STATUS ERD (statusErdFor()). Publishing our request as state
    // would make HA confidently wrong.
    readBackErd = statusErdFor(lastWriteErd);
    LOG("[WRITE] ok - confirming with a read of 0x%04X\n", (unsigned)readBackErd);
  }
  else { writesFailed++; LOGLN("[WRITE] FAILED"); }
}

static void onWriteDone3(void* ctx, GEA3::WriteStatus st)
{
  (void)ctx;
  // 1.121.50: a write the library refused to queue is a failed write (it never went out).
  if(st == GEA3::WriteStatus::refused) LOGLN("[WRITE] refused by the library (not queued)");
  onWriteDoneCommon(st == GEA3::WriteStatus::success);
}

static bool pumpWrites()
{
  // Not while the last write's read-back is pending: the next write's completion
  // would overwrite readBackErd, and only the last write would be confirmed.
  if(writeInFlight || busBusy || readBackErd || writeHead == writeTail) return false;
  PendingWrite& w = writeQueue[writeHead];
  writeHead = (writeHead + 1) % WRITEQ_LEN;
  writeInFlight = true;
  busBusy = true;
  busBusyMs = millis();
  // Writes go to the main board 0xC0, like reads. A broadcast also reached 0x02,
  // and a NOT SUPPORTED from another board could arrive first and report a good
  // write as failed.
  LOG("[WRITE] ERD 0x%04X len %u -> 0x%02X\n", w.erd, (unsigned)w.len, (unsigned)MAIN_BOARD);
  lastWriteErd = w.erd;
  gea3.writeERDAsync(MAIN_BOARD, w.erd, w.bytes, w.len, nullptr, onWriteDone3);
  return true;
}

//  ERD handlers 

static size_t doorIndexForErd(uint16_t erd)
{
  for(size_t i = 0; i < DOOR_COUNT; i++) if(DOOR_ERDS[i].erd == erd) return i;
  return DOOR_COUNT;
}
static size_t onoffIndexForErd(uint16_t erd)
{
  for(size_t i = 0; i < ONOFF_COUNT; i++) if(ONOFF_ERDS[i].erd == erd) return i;
  return ONOFF_COUNT;
}

// Big-endian reader, defined up here because the decoders below need it (.ino
// prototype injection is not reliable for statics).
static int32_t be16(const uint8_t* d) {
  return ((int32_t)d[0] << 8) | (int32_t)d[1];
}

// A thermistor that is open, shorted or absent reports a rail value. Passing
// those through would put a fake -300 F spike into Home Assistant's history
// and poison every statistic derived from it.
static bool plausibleTemp100(int16_t raw)
{
  return raw > -6000 && raw < 20000;      // -60 F .. +200 F
}

static void onFfActual(const uint8_t* d, uint8_t len)
{
  if(len < 2) return;
  int16_t v = (int16_t)be16(d);
  if(plausibleTemp100(v)) publishTemp100("temp/fresh_food_actual", v, pub.ffActual);
}

static void onFzActual(const uint8_t* d, uint8_t len)
{
  if(len < 2) return;
  int16_t v = (int16_t)be16(d);
  if(plausibleTemp100(v)) publishTemp100("temp/freezer_actual", v, pub.fzActual);
}

// GE's enum for 0x101D byte 0, all 30 names of GE's 2026-12-16 file (1.121.53).
// An unlisted value shows its number.
static const char* refrigeratorModelName(uint8_t v)
{
  static char other[16];
  switch(v) {
    case 0:   return "Bottom Freezer (French Door)";
    case 1:   return "Bottom Freezer (one door)";
    case 2:   return "Side-By-Side";
    case 3:   return "Single Cabinet Fresh Food";
    case 4:   return "Single Cabinet Freezer";
    case 5:   return "Top Freezer";
    case 6:   return "Convertible Drawer - Double Drawer Bottom Freezer";
    case 7:   return "Convertible Drawer - Quad Door";
    case 8:   return "F&P Wine Column";
    case 9:   return "F&P Columns B";
    case 10:  return "Dual Zone Wine Chiller";
    case 11:  return "Beverage Center";
    case 12:  return "F&P Columns Fresh Food";
    case 13:  return "F&P Columns Freezer";
    case 14:  return "F&P 60cm Single Door";
    case 15:  return "F&P 60cm Multi-Door";
    case 16:  return "F&P RF605 Platform";
    case 17:  return "F&P ActiveSmart Freestanding";
    case 18:  return "F&P ActiveSmart Built In";
    case 19:  return "Haier Counter Depth Platform";
    case 20:  return "Convertible Drawer - Single Fresh Food Door With Double Drawer Bottom Freezer";
    case 21:  return "F&P Under Counter";
    case 22:  return "F&P 36 Inch MultiDoor";
    case 23:  return "F&P RF680 Platform";
    case 24:  return "F&P RB60 Platform";
    case 25:  return "Double Under Counter Convertible Drawer";
    case 26:  return "F&P 905 Platform";
    case 27:  return "Single Cabinet Fresh Food With Deli Pan Under Counter";
    case 28:  return "Haier HRF590 Platform";
    case 29:  return "Haier HRF650 SBS Platform";
    default:
      snprintf(other, sizeof(other), "Unknown (%u)", (unsigned)v);
      return other;
  }
}

// 0x105E: int16 degF x 100, big-endian, same encoding as 0x105C / 0x105D.
static void onDrawerDisplay(const uint8_t* d, uint8_t len)
{
  if(len < 2) return;
  int16_t v = (int16_t)((d[0] << 8) | d[1]);
  if(plausibleTemp100(v)) publishTemp100("temp/drawer_display", v, pub.drawerDisplay);
}

static char lastDrWindow[16] = "";
static void onDrWindow(const uint8_t* d, uint8_t len)
{
  if(len < 2) return;
  if(d[0] > 23 || d[1] > 23) return;          // hours, not a temperature
  char w[16];
  snprintf(w, sizeof(w), "%02u:00-%02u:00", (unsigned)d[0], (unsigned)d[1]);
  publishText("info/dr_window", w, lastDrWindow, sizeof(lastDrWindow));

  // DEFROST DELAY ENABLE (GE's name for 0x102A; the object ids still say dr_):
  // 0000 = disabled (proven 2026-09-08/09: writing 0000
  // stopped the nightly load reduction). Turning the switch OFF destroys the
  // hours, so the last non-zero window is kept in NVS ("drwin") and restored on ON.
  uint16_t pair = ((uint16_t)d[0] << 8) | d[1];
  if(pair && pair != drWindowSaved) {
    drWindowSaved = pair;
    busPrefs.putUShort("drwin", pair);
    LOG("[DR] window remembered: %02u:00-%02u:00\n", (unsigned)d[0], (unsigned)d[1]);
  }
  publishBool("info/dr_enabled", pair != 0, pub.drEnabled);
}

static void onServiceMode(const uint8_t* d, uint8_t len)
{
  if(len < 1) return;
  const char* t;
  switch(d[0]) {
    case 0:  t = "Inactive";          break;
    case 1:  t = "ACTIVE - NOT COOLING"; break;
    case 2:  t = "Entering";          break;
    case 3:  t = "Exiting";           break;
    default: t = "Unknown";           break;
  }
  publishText("info/service_mode", t, lastServiceMode, sizeof(lastServiceMode));
}

static void onModelInfo(const uint8_t* d, uint8_t len)
{
  if(len < 3) return;
  char buf[112];   // fits the longest model name
  // GE ERD spec 2025 (erdspec_ge_2025, 0x101D): byte 1 = Application ID, byte 2 =
  // Major Configuration Type - not a board version (12-08 review B-2).
  snprintf(buf, sizeof(buf), "%s (app %u, config %u)",
           refrigeratorModelName(d[0]), (unsigned)d[1], (unsigned)d[2]);
  publishText("info/model", buf, lastModelInfo, sizeof(lastModelInfo));
}

// 0x1202 / 0x1205 - the setpoints this appliance actually uses. One byte,
// whole degrees F. Verified by two panel changes: 0x1202 went 0x26 -> 0x28 as the
// panel went 38 -> 40, and it was the ONLY ERD of 209 carrying that value.
static void onFfSetpoint12(const uint8_t* d, uint8_t len)
{
  if(len < 1) return;
  publishNum16("setpoint/fresh_food", (int8_t)d[0], pub.ffSet);
}

static void onFzSetpoint12(const uint8_t* d, uint8_t len)
{
  if(len < 1) return;
  publishNum16("setpoint/freezer", (int8_t)d[0], pub.fzSet);
}

// 0x1201 / 0x1204 - [min, max, factory default]. The appliance's own limits.
// They reach HA only at the next discovery pass (nothing re-runs it when they
// arrive), so the number entities keep the limits of the last pass.
// They agree exactly with the compiled-in defaults, which is a good sign the
// decode is right rather than a coincidence of three bytes.
static void onFfLimits12(const uint8_t* d, uint8_t len)
{
  if(len < 2) return;
  ffMin = (int8_t)d[0]; ffMax = (int8_t)d[1];
  LOG("[BUS] fresh food limits %d..%d (default %d)\n",
      (int)ffMin, (int)ffMax, len >= 3 ? (int)(int8_t)d[2] : 0);
}

static void onFzLimits12(const uint8_t* d, uint8_t len)
{
  if(len < 2) return;
  fzMin = (int8_t)d[0]; fzMax = (int8_t)d[1];
  LOG("[BUS] freezer limits %d..%d (default %d)\n",
      (int)fzMin, (int)fzMax, len >= 3 ? (int)(int8_t)d[2] : 0);
}

// 0x1254 - the ACTIVE drawer selection, [index, 00, tempF x100]. Matched on the
// TEMPERATURE, which comes from the appliance's own preset ERDs (the index is one
// below the preset table's mode code).
static void onDrawerSelect(const uint8_t* d, uint8_t len)
{
  if(len < 4) return;
  int16_t t = (int16_t)(((uint16_t)d[2] << 8) | d[3]);
  if(!plausibleTemp100(t)) return;
  publishTemp100("drawer/target", t, pub.drawerTarget);
  int whole = (t + (t < 0 ? -50 : 50)) / 100;
  for(size_t i = 0; i < DRAWER_MODE_COUNT; i++) {
    if(DRAWER_MODES[i].tempF == whole) {
      char lbl[24]; drawerModeLabel(DRAWER_MODES[i], lbl, sizeof(lbl));
      publishText("drawer/mode", lbl, lastDrawerMode, sizeof(lastDrawerMode));
      return;
    }
  }
}

static void onInteriorLight(const uint8_t* d, uint8_t len)
{
  if(len < 1 || d[0] == 0xFF) return;
  publishNum16("light/interior", d[0], pub.interiorLight);
}

static void onRecessLight(const uint8_t* d, uint8_t len)
{
  if(len < 1 || d[0] == 0xFF) return;   // FF is the idle value every Request
  publishNum16("light/recess", d[0], pub.recessLight);
}

static void onEnergy(const uint8_t* d, uint8_t len)
{
  if(len < 4) return;
  int32_t wh = ((int32_t)d[0] << 24) | ((int32_t)d[1] << 16) |
               ((int32_t)d[2] << 8)  |  (int32_t)d[3];
  publishNum("energy", wh, pub.energyWh);
}

// 0xE102 = lifetime powered minutes (GE ServiceDiagnosticsRunTimeInMinutes), pushed every minute and
// published in whole HOURS (24 publishes a day, not 1,440). It survives a power
// cut and stops while unpowered, so it also shows how long an outage lasted.
static void onPoweredMinutes(const uint8_t* d, uint8_t len)
{
  static int32_t shadow = -1;
  if(len < 4) return;
  uint32_t mins = ((uint32_t)d[0] << 24) | ((uint32_t)d[1] << 16) |
                  ((uint32_t)d[2] << 8)  |  (uint32_t)d[3];
  publishNum("appliance/powered_hours", (int32_t)(mins / 60), shadow);
}

// 0x0701 reset reason (GE spec): byte 0 = source (0 Software, 1 Watchdog,
// 2 Power on, 3 Unknown), byte 1 = metadata.
static void onResetReason(const uint8_t* d, uint8_t len)
{
  static char shadow[24] = "";
  if(len < 1) return;
  static const char* const SRC[] = { "Software", "Watchdog", "Power on", "Unknown" };
  char txt[24];
  const char* s = d[0] < 4 ? SRC[d[0]] : "Other";
  if(len >= 2) snprintf(txt, sizeof(txt), "%s (0x%02X)", s, (unsigned)d[1]);
  else         snprintf(txt, sizeof(txt), "%s", s);
  publishText("appliance/reset_reason", txt, shadow, sizeof(shadow));
}

// True for alert bits that report a normal STATE rather than an alarm: excluded
// from Any Alert and shown as plain On/Off. Convertible Door Opened is NOT one -
// it trips only after the drawer has been open ~2 min.
static bool alertIsState(const char* oid)
{
  // "alert_secondary_drawer_temp" is the Secondary Drawer Temp MET notification
  // (its oid lacks "temp_met"; 12-08 review R-2; not supported on this unit).
  return strstr(oid, "_full") || strstr(oid, "temp_met") ||
         strcmp(oid, "alert_secondary_drawer_temp") == 0 ||
         strcmp(oid, "alert_freezer_door_opened") == 0;
}

// ERD 0x122E: 32 bytes = 16 supported + 16 active; notification n is bit (n % 8)
// of byte (n / 8), LSB first - see ALERT_BITS.
static void onAlerts(const uint8_t* d, uint8_t len)
{
  if(len < 32) return;
  // A value arrived, so the ERD exists: undo a single NOT SUPPORTED answer at the
  // boot read, which hid every alert entity (11-20 review A-L2). If that happened
  // after the mask was learned, discovery runs again to declare them.
  if(!alertsPresent) {
    alertsPresent = true;
    if(alertMaskKnown) { alertRediscoverPending = true; discoverySkipped = false; }
  }
  // GE's spec: [0..15] Supported Notifications, [16..31] Notifications.
  // An unsupported bit that happens to read 1 is noise, not an alarm, so
  // the active half is masked by the supported half before publishing.
  const uint8_t* supported = d;
  const uint8_t* active    = d + 16;
  bool any = false;
  for(size_t i = 0; i < ALERT_COUNT; i++) {
    uint8_t idx = ALERT_BITS[i].idx, bit = ALERT_BITS[i].bit;
    if(!((supported[idx] >> bit) & 1)) continue;   // not fitted on this unit
    bool on = (active[idx] >> bit) & 1;
    if(on && !alertIsState(ALERT_BITS[i].oid)) any = true;   // alarms only
    publishBool(ALERT_BITS[i].sub, on, alertShadow[i]);
  }
  publishBool("alert/any", any, anyAlertShadow);

  // Publishing the mask makes "why is that alert missing?" answerable
  // without a scan: if its bit is 0 here, this appliance does not have it.
  // Only the FIRST 4 of the 16 supported bytes are published: every entry in
  // ALERT_BITS uses bytes 0-2, so the other 12 carry nothing this bridge maps.
  char hex[40];
  int n = 0;
  for(uint8_t i = 0; i < 4 && n < (int)sizeof(hex) - 3; i++) {
    n += snprintf(hex + n, sizeof(hex) - n, "%02X", supported[i]);
  }
  publishText("alert/supported_mask", hex, lastAlertMask, sizeof(lastAlertMask));
  for(uint8_t i = 0; i < 4; i++) alertMask[i] = supported[i];
  // First sight of the mask. Boot discovery ran without it and declared every
  // alert, so ask loop() to re-run discovery and delete the unsupported ones.
  if(!alertMaskKnown) alertRediscoverPending = true;
  alertMaskKnown = true;
}

// Some GE string ERDs are length-prefixed rather than raw ASCII. Detect
// a leading count byte and skip it; otherwise take the whole payload.
static void onSerial(const uint8_t* d, uint8_t len)
{
  const uint8_t* p = d;
  uint8_t n = len;
  if(len >= 2 && d[0] > 0 && d[0] <= len - 1 && (d[0] < 32 || d[0] > 126)) {
    p = d + 1;
    n = d[0];
  }
  char buf[24];
  size_t w = 0;
  for(uint8_t i = 0; i < n && w < sizeof(buf) - 1; i++) {
    if(p[i] >= 32 && p[i] < 127) buf[w++] = (char)p[i];
  }
  buf[w] = '\0';
  if(w) publishText("info/serial", buf, lastSerial, sizeof(lastSerial));
}

static void onSoundLevel(const uint8_t* d, uint8_t len)
{
  if(len < 1 || d[0] == 0xFF) return;
  publishNum16("info/sound_level", d[0], pub.soundLevel);
}

// GE's own enum for ERD 0x1019, every name in appliance_api_erd_definitions.json of
// 2026-12-16 (1.121.53: 11-21 were missing). An unlisted value shows its number.
// This appliance reports 0x05 = XWFE, which is what the owner's manual says.
static const char* filterTypeName(uint8_t v)
{
  static char other[16];
  switch(v) {
    case 0:   return "RPWF";
    case 1:   return "RPWFE";
    case 2:   return "MWF";
    case 3:   return "MWFE";
    case 4:   return "XWF";
    case 5:   return "XWFE";
    case 6:   return "ZWFE";
    case 7:   return "ZWFUV";
    case 8:   return "ZWFPFAS";
    case 9:   return "ZWFPLUS";
    case 10:  return "ZWFEC";
    case 11:  return "ZWFEC1";
    case 12:  return "ZWFEC2";
    case 13:  return "ZWFEC3";
    case 14:  return "ZWFSEN";
    case 15:  return "ZWFSEN1";
    case 16:  return "ZWFSEN2";
    case 17:  return "ZWFSEN3";
    case 18:  return "ZWFSEN4";
    case 19:  return "ZWFSEN5";
    case 20:  return "ZWFSEN6";
    case 21:  return "ZWFX1";
    case 22:  return "MSWF";
    case 23:  return "GSWF";
    case 255: return "Feature Unavailable";
    default:
      snprintf(other, sizeof(other), "Unknown (%u)", (unsigned)v);
      return other;
  }
}

static void onFilterType(const uint8_t* d, uint8_t len)
{
  if(len < 1) return;
  publishText("filter/type", filterTypeName(d[0]),
              lastFilterType, sizeof(lastFilterType));
}

// 0xD006 Demand Response Status - every value in GE's spec. An unrecognised value
// prints its raw byte: a catch-all must never read like "no data".
static const char* demandResponseName(uint8_t v)
{
  static char other[24];
  switch(v) {
    case 0x00: return "Not In Demand Response";
    case 0x01: return "In Demand Response";
    case 0x02: return "Temporary Load Reduction";
    // 0x03 is appliance-controlled - the spec says the cloud cannot trigger it.
    case 0x03: return "Appliance Load Reduction";
    case 0x04: return "Temporary Load Increase";
    case 0x05: return "Temperature Offset";
    case 0xFF: return "Invalid";
    default:
      snprintf(other, sizeof(other), "Unrecognized 0x%02X", (unsigned)v);
      return other;
  }
}

static void onDemandResponse(const uint8_t* d, uint8_t len)
{
  if(len < 1) return;
  publishText("info/demand_response", demandResponseName(d[0]),
              lastDemandResponse, sizeof(lastDemandResponse));
}

// Grid Cooling Mode: 0 off, 1 fresh food (both coils), 2 freezer only. Not the
// 3-way valve and not a defrost marker - see ERD_COOLING_STATE. Published raw:
// the entity's history is keyed on the number.
static void onCoolingState(const uint8_t* d, uint8_t len)
{
  if(len < 1) return;
  publishNum16("info/cooling_state", (int16_t)d[0], pub.coolingState);
}

// The board's own defrost stage and freezer heater - see ERD_DEFROST_STAGE.
static void onDefrostStage(const uint8_t* d, uint8_t len)
{
  if(len < 1) return;
  publishNum16("defrost/stage", (int16_t)d[0], pub.defrostStage);
}
// The board's own heater flags (0x12B3 freezer, 0x12F4 fresh food), published as
// on/off. HA times them itself (sensor.fridge_last_defrost); the bridge's heater-
// minute sensors were removed in 1.121.32 (nothing used them).
static void onDefrostFzHeater(const uint8_t* d, uint8_t len)
{
  if(len < 1) return;
  publishBool("defrost/fz_heater_on", d[0] == 0x01, pub.defrostFzHtr);
}
// 1.121.30 - see ERD_DEFROST_FF_HTR and ERD_DISP_WATER.
static void onDefrostFfHeater(const uint8_t* d, uint8_t len)
{
  if(len < 1) return;
  publishBool("defrost/ff_heater_on", d[0] == 0x01, pub.defrostFfHtr);
}
static bool dispWaterNow = false;   // the dispenser is running
static bool iceSizeOk    = false;   // this ice refill's size can be measured - see ERD_ICE_VALVE
static void onDispWater(const uint8_t* d, uint8_t len)
{
  if(len < 1) return;
  dispWaterNow = d[0] == 0x01;
  if(dispWaterNow) iceSizeOk = false;
  publishBool("dispenser/water_on", d[0] == 0x01, pub.dispWater);
}

// PRESENCE - see ERD_PRESENCE. presenceRaw is the board's last value; the entity
// goes ON with it and OFF only once it has been 0 for PRESENCE_HOLD_MS, which
// presenceTick() checks from loop(). The first value after boot goes out as it
// is. An undelivered ON or OFF is retried by presenceTick().
static bool     presenceRaw   = false;
static uint32_t presenceOffMs = 0;
static size_t   presenceIdx   = ONOFF_COUNT;   // its row in ONOFF_ERDS, once seen
static void onPresence(size_t oi, bool on)
{
  presenceIdx = oi;
  presenceRaw = on;
  if(on) { publishBool(ONOFF_ERDS[oi].sub, true, onoffShadow[oi]); return; }
  presenceOffMs = millis();
  if(onoffShadow[oi] < 0) publishBool(ONOFF_ERDS[oi].sub, false, onoffShadow[oi]);
}
static void presenceTick()
{
  if(presenceIdx >= ONOFF_COUNT || !bridgeMqttConnected() || pubBackoffActive()) return;
  int16_t& sh = onoffShadow[presenceIdx];
  if(presenceRaw) { if(sh != 1) publishBool(ONOFF_ERDS[presenceIdx].sub, true, sh); return; }
  if(sh != 0 && millis() - presenceOffMs >= PRESENCE_HOLD_MS)
    publishBool(ONOFF_ERDS[presenceIdx].sub, false, sh);
}

// 1.121.28 - see ERD_DEFROST_ABNORMAL for all five.
static void onDefrostAbnormal(const uint8_t* d, uint8_t len)
{
  if(len < 1) return;
  publishBool("defrost/abnormal", d[0] == 0x01, pub.defrostAbnormal);
}
static void onIceRate(const uint8_t* d, uint8_t len)
{
  if(len < 1) return;
  publishBool("ice/rate_active", d[0] == 0x01, pub.iceRate);
}
static void onCoolingSpeed(const uint8_t* d, uint8_t len)
{
  if(len < 1) return;
  publishNum16("info/cooling_speed", (int16_t)d[0], pub.coolingSpeed);
}
static void onFfFanControl(const uint8_t* d, uint8_t len)
{
  if(len < 4) return;
  uint16_t rpm = ((uint16_t)d[2] << 8) | d[3];
  if(rpm > 5000) return;                    // not a fan speed - leave the last value
  publishNum16("fan/ff_target_rpm", (int16_t)rpm, pub.ffFanRpm);
}
static void onAmbientHumidity(const uint8_t* d, uint8_t len)
{
  if(len < 2) return;
  uint16_t v = ((uint16_t)d[0] << 8) | d[1];
  if(v > 10000) return;                     // over 100.00 % - not a reading
  publishTempStep("ambient/humidity", (int16_t)v, pub.humidity);
}

// ============================================================================
// DEFROST WATCH: both evaporator coils, read every 60 s by the thermistor lane.
// What it still produces (1.121.32), once per heated defrost: each coil's PEAK
// temperature (defrost/fz_peak, defrost/ff_peak), which coils took part
// (defrost/kind) and, last, the defrost event number (defrost/seq) that HA's
// defrost report triggers on. The heater times and the "defrost seen" flag it
// used to estimate went in 1.121.32: the board's own stage and heater flags
// (0x12B2 / 0x12B3 / 0x12F4) replaced them and nothing used them.
//   start - the coil rises above 32 F (freezer) / 40 F (fresh food) after a
//           reading below it this boot; normal cycling never gets there.
//   end   - 5 F back below the start threshold, at least 2 min after the peak,
//           or 3 h after the start (end lost).
// The watch sees every reading; the coils themselves publish by COIL STEP.
// ============================================================================
// The lane reads five ERDs (both coils and the three air thermistors), one every
// 12 s, so each is read every 60 s.
static const uint32_t THERM_POLL_MS     = 12000;             // 5 ERDs -> 60 s each
struct CoilTrack {
  bool     active; int16_t peak; uint32_t tPeak, tStart, tLastStart;
  bool     seenBelow;   // a reading below the start threshold this boot
};
static CoilTrack coilTrack[2];                                // 0 = freezer 0x1271, 1 = FF 0x1275
static const int16_t COIL_START_X100[2] = { 3200, 4000 };
static const char*   COIL_TAG[2]        = { "fz", "ff" };
static int16_t defrostPeakShadow[2]     = { INT16_MIN, INT16_MIN };
static char    lastDefrostKind[28]      = "";

// ONE NUMBER PER FINISHED DEFROST: the HA defrost report triggers on it changing
// (an HA restart only replays the same number, so it can never fire the report).
// Kept in NVS ("dfseq", one write per defrost), so a reboot continues the count.
static uint32_t defrostSeq       = 0;
static int32_t  defrostSeqShadow = INT32_MIN;
static bool     defrostWasActive = false;
// The latest event's results, kept until delivered (INT16_MIN / "" = none yet).
static int16_t  defrostPeakWant[2]   = { INT16_MIN, INT16_MIN };
static char     defrostKindWant[28]  = "";

// Sends whatever HA does not have yet, in order: each coil's peak, the kind, and
// LAST the event number - which waits until every result before it is
// delivered. Normally just compares (all shadows match).
static void defrostSeqPump()
{
  bool pending = false;
  char sub[32];
  for(uint8_t c = 0; c < 2; c++) {
    if(defrostPeakWant[c] != INT16_MIN) {
      snprintf(sub, sizeof(sub), "defrost/%s_peak", COIL_TAG[c]);
      publishTemp100(sub, defrostPeakWant[c], defrostPeakShadow[c]);
      if(defrostPeakShadow[c] != defrostPeakWant[c]) pending = true;
    }
  }
  if(defrostKindWant[0]) {
    publishText("defrost/kind", defrostKindWant, lastDefrostKind, sizeof(lastDefrostKind));
    if(strcmp(defrostKindWant, lastDefrostKind) != 0) pending = true;
  }
  if(!pending) publishNum("defrost/seq", (int32_t)defrostSeq, defrostSeqShadow);
}

// The LAST coil just finished: number the event. defrostSeqPump() sends this
// defrost's results first and the number only after them.
static void defrostEventCheck()
{
  bool active = coilTrack[0].active || coilTrack[1].active;
  if(defrostWasActive && !active) {
    defrostSeq++;
    busPrefs.putULong("dfseq", defrostSeq);
    LOG("[DEFROST] event #%lu complete\n", (unsigned long)defrostSeq);
  }
  defrostWasActive = active;
  defrostSeqPump();
}

// Feeds one coil reading (degF x 100) to the tracker. Publishing is separate
// (COIL STEP in publishProbe()).
static void defrostSample(uint8_t c, int16_t v)
{
  CoilTrack& k = coilTrack[c];
  uint32_t now = millis();
  // A defrost START is a RISE through the threshold, so it needs a reading below it
  // first, this boot. Otherwise the first reading after a long power cut (coil
  // warm) would count as a start; a defrost already running at boot is skipped.
  if(v <= COIL_START_X100[c]) k.seenBelow = true;
  if(!k.active && k.seenBelow && v > COIL_START_X100[c]) {
    k.active = true; k.tStart = now; k.peak = v; k.tPeak = now;
    k.tLastStart = now ? now : 1;
    LOG("[DEFROST] %s coil above %d F: %d F\n", COIL_TAG[c],
        (int)(COIL_START_X100[c] / 100), (int)(v / 100));
  }
  else if(k.active) {
    if(v > k.peak) { k.peak = v; k.tPeak = now; }
    bool cooled = v < COIL_START_X100[c] - 500 && now - k.tPeak > 120000UL;
    bool stale  = now - k.tStart > 3UL * 3600000UL;          // lost the end - give up
    if(cooled || stale) {
      k.active = false;
      // A timed-out event (coil never cooled) needs a reading below the start
      // again before the next one, or a coil that stays warm would open a new
      // event every 3 h (12-08 review R-1).
      if(stale) k.seenBelow = false;
      // One publish per EVENT, even when the peak repeats the last one: reset the
      // shadow; defrostSeqPump() sends it and re-sends until delivered.
      defrostPeakWant[c] = k.peak; defrostPeakShadow[c] = INT16_MIN;
      // Combined, or one coil alone? The other coil started within 45 min.
      const CoilTrack& o = coilTrack[c ^ 1];
      int32_t dd = (int32_t)(k.tStart - o.tLastStart);
      if(dd < 0) dd = -dd;
      bool both = o.active || (o.tLastStart && dd <= (int32_t)(45UL * 60000UL));
      snprintf(defrostKindWant, sizeof(defrostKindWant), "%s",
               both ? "freezer + fresh food" : (c == 0 ? "freezer only" : "fresh food only"));
      LOG("[DEFROST] %s done: peak %d F%s\n", COIL_TAG[c],
          (int)(k.peak / 100), stale ? " (timed out)" : "");
    }
  }
  defrostEventCheck();   // numbers the event when the last coil finishes; retries delivery
}

// AIR THERMISTORS EVERY 60 s: 0x126F fresh-food air outlet (Service Mode test
// 24), 0x1270 freezer air (test 27), 0x12F1 drawer air (test 32), read in the
// thermistor lane with the coils, so a door opening shows within a minute. They
// publish by TEMPERATURE STEP like every other probe (until 1.121.18: a 1 F gate,
// drawer 0.5 F, plus a timed send every 14 min).

// A thermistor reading outside -60..+200 F is a sensor fault (open, shorted or
// absent), not a temperature: probePlausible() keeps it out of HA and out of the
// defrost watch, and logs it once each time a sensor goes bad.
// publishProbe() below handles probe ERDs from polled reads and overheard frames
// alike; it returns true when it handled the ERD, so applyErd() can stop.
static bool probePlausible(uint16_t erd, int16_t v)
{
  static uint32_t badMask = 0;                     // bit i = PROBE_ERDS[i] reading bad
  uint32_t bit = 0;
  for(size_t i = 0; i < PROBE_COUNT && i < 32; i++) if(PROBE_ERDS[i] == erd) bit = 1UL << i;
  if(plausibleTemp100(v)) { badMask &= ~bit; return true; }
  if(!(badMask & bit)) {
    badMask |= bit;
    LOG("[PROBE] 0x%04X reads %d (x100) - sensor fault? not published\n", erd, (int)v);
  }
  return false;
}

static bool publishProbe(uint16_t erd, const uint8_t* d, uint8_t len)
{
  // The two coils feed the defrost watch first, every reading; they publish below
  // by COIL STEP (3 F, or on crossing 32 F).
  if(erd == 0x1271 || erd == 0x1275) {
    if(len < 2) return true;
    int16_t cv = (int16_t)((d[0] << 8) | d[1]);
    if(!probePlausible(erd, cv)) return true;   // never into the defrost watch
    defrostSample(erd == 0x1271 ? 0 : 1, cv);   // every reading; publishing is below
  }

  // The 30-byte block: 15 int16 values in one read. Fields 0-12 are temperatures
  // in degF x100 (BLOCK_1297_GRID); 13-14 have no known unit.
  if(erd == 0x1297) {
    if(len < 20) return true;
    uint8_t nf = (len >= BLOCK_1297_FIELDS * 2) ? BLOCK_1297_FIELDS : BLOCK_1297_TEMPS;
    char sub[40];
    for(uint8_t i = 0; i < nf; i++) {
      int16_t v = (int16_t)((d[i * 2] << 8) | d[i * 2 + 1]);
      // Fields 0-12 are temperatures: a rail value (0x7FFF = 327.67 F) must not
      // reach the entity and its statistics, as for every other probe (11-20
      // review A-L4). 13-14 are unknown and not range-checked.
      if(i < BLOCK_1297_GRID && !plausibleTemp100(v)) continue;
      snprintf(sub, sizeof(sub), "probe/1297_%u", (unsigned)i);
      publishTempStep(sub, v, blockShadow[i]);
    }
    return true;
  }

  for(size_t i = 0; i < PROBE_COUNT; i++) {
    if(PROBE_ERDS[i] != erd) continue;
    if(len < 2) return true;
    int16_t v = (int16_t)((d[0] << 8) | d[1]);
    const RawProbe* rp = rawProbe(erd);   // raw integer
    if(rp) { publishNum16(rp->sub, v, probeShadow[i]); return true; }
    if(!probePlausible(erd, v)) return true;   // sensor fault, not a value
    const NamedProbe* np = namedProbe(erd);
    if(np) {
      if(erd == 0x1271 || erd == 0x1275) publishCoilStep(np->sub, v, probeShadow[i]);
      else publishTempStep(np->sub, v, probeShadow[i]);
      return true;
    }
    char sub[32];
    snprintf(sub, sizeof(sub), "probe/%04X", (unsigned)erd);
    publishTempStep(sub, v, probeShadow[i]);
    return true;
  }
  return false;
}

static int16_t filterVolShadow  = INT16_MIN;
static int16_t filterDaysLeftShadow = INT16_MIN;
static int16_t filterDaysShadow = INT16_MIN;
static int16_t filterLifeShadow = INT16_MIN;
static int16_t lastVolPct100    = -1;    // volume % x100, -1 = not yet seen
static int16_t lastTimePct100   = -1;    // time   % x100

// Publish the number the APPLIANCE would show: the worse of time and volume.
static void publishCombinedLife()
{
  if(lastVolPct100 < 0 || lastTimePct100 < 0) return;   // need both halves
  int16_t worse = lastVolPct100 < lastTimePct100 ? lastVolPct100 : lastTimePct100;
  publishScaled100("filter/life_pct", worse, filterLifeShadow);
}

static int16_t waterTotalShadow = INT16_MIN;

// MEASURED: 26,300 counts per US gallon (three dispenses of known volume,
// 2026-09-07, +/- ~5%). At that rate the 2,176,000-count span is ~83 gallons, not
// GE's rated 170 - unresolved, and it affects only the absolute gallons; the
// percentage is 0x126E / 2,176,000 either way.
static const uint32_t COUNTS_PER_GALLON = 26300;

// 0x126D - DAYS SINCE THE FILTER WAS CHANGED (ticks once a day). GE rates the
// XWFE at 6 months OR 170 gallons, whichever comes first, so the appliance shows
// the WORSE of time and volume.
static const uint16_t ERD_FILTER_DAYS   = 0x126D;
static const uint16_t FILTER_RATED_DAYS = 183;

static uint32_t filterRemain = 0;      // 0x126E as last received, 0 = none yet
static int16_t  filterAgeDays = -1;    // 0x126D as last received, -1 = none yet

// DAYS REMAINING: whichever of the two limits comes first - six months, or the rated
// volume at the average pace since the filter was changed. Until 1.121.46 this was
// the six-month limit alone (it said 129 on 12-25; the pace gave 59). The fridge's own
// figure (0x1237, bytes 2-3) said 95: it is only the volume percent of 183 days, not a
// forecast. In the first FILTER_PACE_MIN_DAYS the pace means nothing (a new filter is
// flushed), so the time limit stands alone.
static const int16_t FILTER_PACE_MIN_DAYS = 7;
static void publishFilterDaysLeft()
{
  if(filterAgeDays < 0 || lastVolPct100 < 0) return;   // need both halves
  int32_t left = (int32_t)FILTER_RATED_DAYS - filterAgeDays;
  if(left < 0) left = 0;
  uint32_t used = FILTER_VOL_TOTAL - filterRemain;
  if(filterAgeDays >= FILTER_PACE_MIN_DAYS && used > 0) {
    // 64-bit: counts x days overflows 32 bits. Rounded to the nearest day.
    uint64_t pace = ((uint64_t)filterRemain * (uint32_t)filterAgeDays + used / 2) / used;
    if(pace < (uint64_t)left) left = (int32_t)pace;
  }
  publishNum16("filter/days_left", (int16_t)left, filterDaysLeftShadow);
}

// Percent of the filter's rated volume left. Published with two decimals
// because one dispensed litre is only ~0.3% - a whole-number sensor would sit
// still for days and look broken.
static void onFilterVolume(const uint8_t* d, uint8_t len)
{
  if(len < 4) return;
  uint32_t remain = ((uint32_t)d[0] << 24) | ((uint32_t)d[1] << 16) |
                    ((uint32_t)d[2] << 8)  |  (uint32_t)d[3];
  if(remain > FILTER_VOL_TOTAL) return;            // implausible - ignore
  filterRemain = remain;                           // the ice refill meter reads it
  // x10000 so publishScaled100() renders it as a 2-decimal percentage.
  // 64-bit intermediate: remain * 10000 overflows 32 bits.
  int16_t pct = (int16_t)(((uint64_t)remain * 10000ULL) / FILTER_VOL_TOTAL);
  publishScaled100("filter/volume_pct", pct, filterVolShadow);
  lastVolPct100 = pct;
  publishCombinedLife();
  publishFilterDaysLeft();

  // TOTAL WATER THROUGH THE FILTER, gallons x100. Not "dispensed": it includes the
  // automatic icemaker (~0.24-0.74 gal/day).
  uint32_t used = FILTER_VOL_TOTAL - remain;
  publishScaled100("water/total_gal",
                   (int16_t)((used * 100UL) / COUNTS_PER_GALLON), waterTotalShadow);

}

static void onFilterDays(const uint8_t* d, uint8_t len)
{
  if(len < 1) return;
  uint16_t days = (len >= 2) ? (uint16_t)((d[0] << 8) | d[1]) : d[0];
  if(days > 2000) return;                       // implausible - ignore
  publishNum16("filter/age_days", (int16_t)days, filterDaysShadow);
  filterAgeDays = (int16_t)days;
  // Time left as a percent: 183 days = six months (service manual 31-9326).
  int32_t left = (int32_t)FILTER_RATED_DAYS - (int32_t)days;
  if(left < 0) left = 0;
  lastTimePct100 = (int16_t)((left * 10000L) / FILTER_RATED_DAYS);
  publishCombinedLife();
  publishFilterDaysLeft();
}

// ICE REFILL METER - see ERD_ICE_VALVE.
static int8_t   iceValve       = -1;     // last 0x12DE, -1 = none since boot
static uint32_t iceOpenMs      = 0;      // 0 = its opening was not seen
static uint32_t iceCloseMs     = 0;
static uint32_t iceStartRemain = 0;      // 0x126E as the valve opened
static bool     iceSettling    = false;  // closed, waiting for the new 0x126E
static int16_t  iceFillS  = INT16_MIN, iceFillSShadow  = INT16_MIN;   // seconds x100: last refill / published
static int16_t  iceFillOz = INT16_MIN, iceFillOzShadow = INT16_MIN;   // US fl oz x100, same pair
static void onIceValve(const uint8_t* d, uint8_t len)
{
  if(len < 1 || d[0] > 1) return;
  int8_t was = iceValve;
  iceValve = (int8_t)d[0];
  if(was < 0 || was == iceValve) return;   // the first value after boot, or a repeat
  if(iceValve == 1) {
    iceOpenMs      = erdRxMs ? erdRxMs : 1;
    iceStartRemain = filterRemain;
    iceSizeOk      = filterRemain != 0 && !dispWaterNow;
    iceSettling    = false;
  }
  else {
    iceCloseMs  = erdRxMs;
    iceSettling = iceOpenMs != 0;
  }
}
// From loop(). A value that could not be published is retried on a later pass.
static void iceRefillTick()
{
  if(iceSettling && millis() - iceCloseMs >= ICE_SETTLE_MS) {
    iceSettling = false;
    uint32_t ms = iceCloseMs - iceOpenMs;
    iceOpenMs = 0;
    if(ms > 300000UL) ms = 300000UL;               // int16 x100 ends at 327 s
    iceFillS = (int16_t)(ms / 10);
    uint32_t used = iceStartRemain - filterRemain;   // 0x126E counts down
    bool sized = iceSizeOk && filterRemain <= iceStartRemain && used <= COUNTS_PER_GALLON;
    if(sized) iceFillOz = (int16_t)((used * 12800UL + COUNTS_PER_GALLON / 2) / COUNTS_PER_GALLON);
    LOG("[ICE] refill: valve open %lu ms, %lu counts%s\n", (unsigned long)ms,
        (unsigned long)(sized ? used : 0), sized ? "" : " (size not measured)");
  }
  if(!bridgeMqttConnected() || pubBackoffActive()) return;
  if(iceFillS  != iceFillSShadow)  publishScaled100("ice/refill_s",  iceFillS,  iceFillSShadow);
  if(iceFillOz != iceFillOzShadow) publishScaled100("ice/refill_oz", iceFillOz, iceFillOzShadow);
}

// SERVICE VALUES - see SVC_ERDS.
static size_t svcIndexForErd(uint16_t erd)
{
  for(size_t i = 0; i < SVC_COUNT; i++) if(SVC_ERDS[i].erd == erd) return i;
  return SVC_COUNT;
}

// GE's label for a code, from "0=Off|1=On"; an unlisted code -> "Unknown (n)".
static const char* svcLabel(const char* labels, int code, char* out, size_t n)
{
  const char* p = labels;
  while(p && *p) {
    char* end = nullptr;
    long v = strtol(p, &end, 10);
    if(end && *end == '=') {
      const char* text = end + 1;
      const char* bar = strchr(text, '|');
      size_t len = bar ? (size_t)(bar - text) : strlen(text);
      if(v == code) {
        if(len >= n) len = n - 1;
        memcpy(out, text, len);
        out[len] = '\0';
        return out;
      }
      p = bar ? bar + 1 : nullptr;
    } else break;
  }
  snprintf(out, n, "Unknown (%d)", code);
  return out;
}

static bool applySvcErd(uint16_t erd, const uint8_t* d, uint8_t valueSize)
{
  size_t i = svcIndexForErd(erd);
  if(i >= SVC_COUNT) return false;
  const SvcErd& s = SVC_ERDS[i];
  svcFail[i] = 0;
  char sub[48], t[96];
  snprintf(sub, sizeof(sub), "svc/%s", s.oid);
  switch(s.kind) {
    case SVC_ENUM: {
      if(valueSize < 1 || (int16_t)d[0] == svcShadow[i]) break;
      char label[48];
      svcLabel(s.labels, d[0], label, sizeof(label));
      snprintf(t, sizeof(t), "%s/%s", TOPIC_ROOT, sub);
      if(publishRaw(t, label)) { svcShadow[i] = d[0]; LOG("[PUB] %s = %s\n", t, label); }
      break;
    }
    case SVC_U8:
      if(valueSize >= 1) publishNum16(sub, (int16_t)d[0], svcShadow[i]);
      break;
    case SVC_U16:
      if(valueSize >= 2) publishNum16(sub, (int16_t)(((uint16_t)d[0] << 8) | d[1]), svcShadow[i]);
      break;
    case SVC_RPM: {
      if(valueSize < 2) break;
      int16_t rpm = (int16_t)(((uint16_t)d[0] << 8) | d[1]);
      // The step never holds back a stop or a start: 0 <-> running always goes out.
      bool edge = svcShadow[i] != UNSET16 && ((svcShadow[i] == 0) != (rpm == 0));
      if(svcShadow[i] == UNSET16 || edge || abs((int)rpm - (int)svcShadow[i]) >= SVC_RPM_STEP)
        publishNum16(sub, rpm, svcShadow[i]);
      break;
    }
    case SVC_TEMP:
      if(valueSize >= 2) publishTempStep(sub, (int16_t)(((uint16_t)d[0] << 8) | d[1]), svcShadow[i]);
      break;
    case SVC_COIL:
      if(valueSize >= 2) publishCoilStep(sub, (int16_t)(((uint16_t)d[0] << 8) | d[1]), svcShadow[i]);
      break;
    case SVC_FAN: {
      if(valueSize < 4) break;
      char sub2[48];
      if((int16_t)d[0] != svcShadow2[i]) {
        char label[16];
        svcLabel("0=PWM %|1=RPM", d[0], label, sizeof(label));
        snprintf(sub2, sizeof(sub2), "svc/%s_type", s.oid);
        snprintf(t, sizeof(t), "%s/%s", TOPIC_ROOT, sub2);
        if(publishRaw(t, label)) { svcShadow2[i] = d[0]; LOG("[PUB] %s = %s\n", t, label); }
      }
      snprintf(sub2, sizeof(sub2), "svc/%s_target", s.oid);
      publishNum16(sub2, (int16_t)(((uint16_t)d[2] << 8) | d[3]), svcShadow[i]);
      break;
    }
    case SVC_HEX: {
      if(valueSize < 1) break;
      char hex[2 * 32 + 1];
      uint8_t n = valueSize > 32 ? 32 : valueSize;
      uint16_t h = 0x5A5A;                       // small hash: publish only on change
      for(uint8_t b = 0; b < n; b++) { snprintf(hex + 2 * b, 3, "%02X", d[b]); h = (uint16_t)((h << 5) ^ (h >> 11) ^ d[b]); }
      if((int16_t)h == UNSET16) h ^= 1;            // never collide with "not sent yet"
      if((int16_t)h == svcShadow[i]) break;
      snprintf(t, sizeof(t), "%s/%s", TOPIC_ROOT, sub);
      bool had = svcShadow[i] != UNSET16;          // a value was sent before this one
      if(publishRaw(t, hex)) {
        svcShadow[i] = (int16_t)h; LOG("[PUB] %s = %s\n", t, hex);
        // 1.121.49: a new filter ID = a new filter -> read the filter type again
        if(had && s.erd == 0x12A7) { lastFilterType[0] = '\0'; LOGLN("[FILTER] new filter ID - filter type re-read"); }
      }
      break;
    }
    default: break;
  }
  return true;
}

static void applyErd(uint16_t erd, const uint8_t* d, uint8_t valueSize)
{
  if(publishProbe(erd, d, valueSize)) return;
  if(applySvcErd(erd, d, valueSize)) return;

  size_t di = doorIndexForErd(erd);
  if(di < DOOR_COUNT) {
    if(valueSize >= 1) {
      if(d[0] == 0xFF) { doorPresent[di] = false; return; }
      publishBool(DOOR_ERDS[di].sub, d[0] == 1, doorShadow[di]);
    }
    return;
  }
  if(applyCounterErd(erd, d, valueSize)) return;
  if(erd == ERD_DISP_WATER) { onDispWater(d, valueSize); return; }
  if(applyWatchErd(erd, d, valueSize)) return;
  size_t oi = onoffIndexForErd(erd);
  if(oi < ONOFF_COUNT) {
    if(valueSize >= 1) {
      if(d[0] == 0xFF) { onoffPresent[oi] = false; return; }
      onoffFail[oi] = 0;
      if(erd == ERD_PRESENCE) onPresence(oi, d[0] == 0x01);   // an event, held - see ERD_PRESENCE
      else publishBool(ONOFF_ERDS[oi].sub, d[0] == 0x01, onoffShadow[oi]);
    }
    return;
  }

  switch(erd) {
    case ERD_FF_ACTUAL:    onFfActual(d, valueSize);          break;
    case ERD_FZ_ACTUAL:    onFzActual(d, valueSize);          break;
    case ERD_FF_SETPOINT:  onFfSetpoint12(d, valueSize);      break;
    case ERD_FZ_SETPOINT:  onFzSetpoint12(d, valueSize);      break;
    case ERD_FF_LIMITS_12: onFfLimits12(d, valueSize);        break;
    case ERD_DRAWER_SELECT: onDrawerSelect(d, valueSize);     break;
    case ERD_FZ_LIMITS_12: onFzLimits12(d, valueSize);        break;
    case ERD_FILTER_VOL_REMAIN: onFilterVolume(d, valueSize); break;
    case ERD_FILTER_DAYS:       onFilterDays(d, valueSize);   break;
    case ERD_INTERIOR_LT:  onInteriorLight(d, valueSize);     break;
    case ERD_RECESS_LT:    onRecessLight(d, valueSize);       break;
    case ERD_COOLING_STATE:onCoolingState(d, valueSize);      break;
    case ERD_DEFROST_STAGE:  onDefrostStage(d, valueSize);    break;
    case ERD_DEFROST_FZ_HTR: onDefrostFzHeater(d, valueSize); break;
    case ERD_DEFROST_FF_HTR: onDefrostFfHeater(d, valueSize); break;
    case ERD_DEFROST_ABNORMAL: onDefrostAbnormal(d, valueSize); break;
    case ERD_ICE_RATE:         onIceRate(d, valueSize);         break;
    case ERD_ICE_VALVE:        onIceValve(d, valueSize);        break;
    case ERD_COOLING_SPEED:    onCoolingSpeed(d, valueSize);    break;
    case ERD_FF_FAN_CONTROL:   onFfFanControl(d, valueSize);    break;
    case ERD_AMBIENT_HUMIDITY: onAmbientHumidity(d, valueSize); break;
    case ERD_ENERGY_WH:   onEnergy(d, valueSize);            break;
    case ERD_POWERED_MIN:  onPoweredMinutes(d, valueSize);    break;
    case ERD_RESET_REASON: onResetReason(d, valueSize);       break;
    case ERD_ALERTS:       onAlerts(d, valueSize);            break;
    case ERD_SERIAL:       onSerial(d, valueSize);            break;
    case ERD_SOUND_LEVEL:  onSoundLevel(d, valueSize);        break;
    case ERD_FILTER_TYPE:  onFilterType(d, valueSize);        break;
    case ERD_DEMAND_RESP:  onDemandResponse(d, valueSize);    break;
    case ERD_MODEL_INFO:   onModelInfo(d, valueSize);         break;
    case ERD_SERVICE_MODE: onServiceMode(d, valueSize);       break;
    case ERD_DRAWER_DISPLAY: onDrawerDisplay(d, valueSize);   break;
    case ERD_DR_WINDOW:      onDrWindow(d, valueSize);        break;
    default: break;
  }
}

static size_t coreIndexForErd(uint16_t erd)
{
  for(size_t i = 0; i < CORE_COUNT; i++) if(CORE_POLL[i] == erd) return i;
  return CORE_COUNT;
}
static size_t diagIndexForErd(uint16_t erd)
{
  for(size_t i = 0; i < DIAG_COUNT; i++) if(DIAG_POLL[i] == erd) return i;
  return DIAG_COUNT;
}

// One place to retire an ERD, whichever list it came from.
static void retireErd(uint16_t erd, const char* why)
{
  char tag[10];
  snprintf(tag, sizeof(tag), "%04X ", erd);
  if(strlen(retiredList) + strlen(tag) < sizeof(retiredList) - 1) {
    strcat(retiredList, tag);
  }
  LOG("[BUS] 0x%04X retired (%s) - this appliance does not have it\n", erd, why);
}

// The COUNTER_ERDS table: one line per counter, no handler of its own.
static bool applyCounterErd(uint16_t erd, const uint8_t* d, uint8_t len)
{
  for(size_t i = 0; i < COUNTER_COUNT; i++) {
    if(COUNTER_ERDS[i].erd != erd) continue;
    if(len < COUNTER_ERDS[i].width) return true;      // ours, but truncated
    uint32_t v = 0;
    for(uint8_t b = 0; b < COUNTER_ERDS[i].width; b++) v = (v << 8) | d[b];
    publishNum(COUNTER_ERDS[i].sub, (int32_t)v, counterShadow[i]);
    return true;
  }
  return false;
}

// The WATCH_ERDS table: one "ERD:len:HEX" line per change - see CHANGE WATCH.
// A line that does not reach the broker leaves the old hash in place, so the
// next arrival of that ERD sends it.
static bool applyWatchErd(uint16_t erd, const uint8_t* d, uint8_t len)
{
  for(size_t i = 0; i < WATCH_COUNT; i++) {
    if(WATCH_ERDS[i] != erd) continue;
    if(len > 16) return true;                         // ours, but longer than any known value
    uint32_t h = 2166136261UL ^ len;                  // FNV-1a over length + bytes
    h *= 16777619UL;
    for(uint8_t b = 0; b < len; b++) { h ^= d[b]; h *= 16777619UL; }
    if(!watchSeen[i]) { watchSeen[i] = true; watchHash[i] = h; return true; }
    if(h == watchHash[i]) return true;
    char line[48];
    int n = snprintf(line, sizeof(line), "%04X:%u:", (unsigned)erd, (unsigned)len);
    for(uint8_t b = 0; b < len && n < (int)sizeof(line) - 2; b++)
      n += snprintf(line + n, sizeof(line) - n, "%02X", d[b]);
    if(publishText("diag/erd_change", line, lastWatchLine, sizeof(lastWatchLine)))
      watchHash[i] = h;
    return true;
  }
  return false;
}

// Is this an ERD we act on? The receive paths drop anything else before it
// reaches applyErd().
static bool erdIsTracked(uint16_t erd)
{
  for(size_t i = 0; i < COUNTER_COUNT; i++) if(COUNTER_ERDS[i].erd == erd) return true;
  if(doorIndexForErd(erd) < DOOR_COUNT)   return true;
  if(onoffIndexForErd(erd) < ONOFF_COUNT) return true;
  for(size_t i = 0; i < CORE_COUNT; i++) if(CORE_POLL[i] == erd) return true;
  for(size_t i = 0; i < DIAG_COUNT; i++) if(DIAG_POLL[i] == erd) return true;
  // PUSHED ERDs that nothing polls: each must be listed here, or the A6 decoder
  // drops its publications.
  if(erd == ERD_DRAWER_DISPLAY || erd == ERD_COOLING_STATE ||
     erd == ERD_SERIAL || erd == ERD_SOUND_LEVEL || erd == ERD_DEMAND_RESP ||
     erd == ERD_SERVICE_MODE || erd == ERD_DR_WINDOW ||
     erd == ERD_DEFROST_STAGE || erd == ERD_DEFROST_FZ_HTR ||
     erd == ERD_DEFROST_FF_HTR || erd == ERD_DISP_WATER ||
     erd == ERD_DEFROST_ABNORMAL || erd == ERD_ICE_RATE ||
     erd == ERD_COOLING_SPEED || erd == ERD_ICE_VALVE) return true;
  for(size_t i = 0; i < WATCH_COUNT; i++) if(WATCH_ERDS[i] == erd) return true;
  // Two more pushed ERDs with their own handlers.
  if(erd == ERD_POWERED_MIN || erd == ERD_RESET_REASON) return true;
  // The 0x120x setpoint block is pushed and in no poll list, so it has to be
  // tracked explicitly or the A6 decoder discards it and the setpoint
  // entities stay empty.
  if(erd == ERD_FF_SETPOINT || erd == ERD_FZ_SETPOINT ||
     erd == ERD_FF_LIMITS_12 || erd == ERD_FZ_LIMITS_12 ||
     erd == ERD_DRAWER_SELECT) return true;
  if(erd == ERD_FILTER_VOL_REMAIN || erd == ERD_FILTER_DAYS) return true;
  // The probes: 0x12A0 is pushed and never polled, so without this line its
  // publications would be dropped and its entity would never update.
  for(size_t i = 0; i < PROBE_COUNT; i++) if(PROBE_ERDS[i] == erd) return true;
  // The service values (1.121.47): four pushed, the rest polled - see SVC_ERDS.
  if(svcIndexForErd(erd) < SVC_COUNT) return true;
  return false;
}

// EVERY VALUE GOES THROUGH THIS QUEUE (1.121.30): publications, overheard
// replies and the answers to our own reads. The bus callbacks run inside the bus
// service burst, where a publish into a stalled socket would hold the UART
// unserviced for seconds (and a defrost end wrote NVS from there); loop() applies
// the queue where MQTT is serviceable. Until 1.121.29 only publications were
// queued. Untracked ERDs and values longer than a slot are dropped, as before.
static void queueErd(uint16_t erd, const uint8_t* data, uint8_t size)
{
  if(!erdIsTracked(erd) || size > sizeof(erdQ[0].data)) return;
  uint8_t next = (uint8_t)((erdQHead + 1) % ERDQ_LEN);
  if(next == erdQTail) { erdQOverflow++; return; }   // drained too slowly
  erdQ[erdQHead].ms   = millis();
  erdQ[erdQHead].erd  = erd;
  erdQ[erdQHead].size = size;
  memcpy(erdQ[erdQHead].data, data, size);
  erdQHead = next;
}

// NATIVE BOARD COMMANDS (the layer beneath the ERDs) are NOT implemented: Native
// Mode turns the appliance's safety algorithms OFF. A monitoring bridge has no
// business near it.

// Give every ERD its chances back. Answers counted before the bus first
// answered say nothing about whether the ERD exists.
static void rearmErdProbes(const char* why)
{
  for(size_t i = 0; i < CORE_COUNT;  i++) { corePresent[i]  = true; coreFail[i]  = 0; }
  for(size_t i = 0; i < DIAG_COUNT;  i++) { diagPresent[i]  = true; diagFail[i]  = 0; }
  for(size_t i = 0; i < DOOR_COUNT;  i++) { doorPresent[i]  = true; }
  for(size_t i = 0; i < ONOFF_COUNT; i++) { onoffPresent[i] = true; onoffFail[i] = 0; }
  for(size_t i = 0; i < SVC_COUNT;   i++) { svcPresent[i]   = true; svcFail[i]   = 0; }
  LOG("[BUS] ERD probes re-armed (%s)\n", why);
}

// Every frame on the bus lands here, requested by us or not - including traffic
// between the appliance's own boards and to its WiFi module (the library is
// patched to listen promiscuously: GEA3.cpp begin(), ignore_destination_address).
// Since 1.121.50 the library's ERD client gets only frames addressed to us or
// broadcast (GEA3.h ClientFilter): it no longer ACKs other nodes' publications or
// takes another node's reply for ours. This handler still sees everything.
static void handleBusPayload(uint8_t source, uint8_t dest, const uint8_t* p, uint8_t len)
{
  // Half-duplex: the MCU sees its own transmissions echoed on RX. Counting
  // those as "sniffed" would make our own polling look like free data.
  if(source == srcAddr) return;                // our own traffic echoed back
  if(len < 1) return;

  if(rawSniff && frameQ) {
    // Every frame as "seq SRC>DST:len:hex". The sequence number makes a gap VISIBLE
    // proof of loss. No rate floor: any floor dropped frames from board 0x02's bursts.
    static uint32_t rawSeq = 0;
    char line[FRAMEQ_TEXT];   // see FRAMEQ_TEXT
    int n = snprintf(line, sizeof(line), "%lu %02X>%02X:%u:",
                     (unsigned long)(++rawSeq), source, dest, (unsigned)len);
    for(uint8_t i = 0; i < len && n < (int)sizeof(line) - 3; i++) {
      n += snprintf(line + n, sizeof(line) - n, "%02X", p[i]);
    }
    // Queue it: never publish from the bus path (it cost an 8.1 s loop pass).
    // A full ring drops the frame - the sequence gap shows it.
    uint8_t next = (uint8_t)((frameQHead + 1) % FRAMEQ_LEN);
    if(next != frameQTail) {
      snprintf(frameQ[frameQHead], FRAMEQ_TEXT, "%s", line);
      frameQHead = next;
    }
  }

  // ---- GEA3 multi-ERD PUBLICATION ---------------------------------------
  //   [0] 0xA6  [1] context  [2] request id  [3] count, then count x
  //   [erd_msb erd_lsb size data...] (tiny_gea3_erd_api.h publication_header_t)
  // Unsolicited. Only the main board 0xC0 publishes TO US; its publications to
  // other nodes are overheard and queued here too. This is the ONLY place a
  // publication is taken, and only publications addressed to US prove our own
  // subscription.
  if(p[0] == 0xA6 && len >= 4) {
    if(dest == srcAddr) {
      lastOurPushMs = millis() ? millis() : 1;
      if(!subProven) {
        subProven = true;
        LOGLN("[SUB] *** a board is publishing TO US - our subscription works ***");
      }
    }
    busAlive = true;
    // ONLY THE MAIN BOARD'S values are applied (1.121.30). Every ERD this bridge
    // tracks is 0xC0's; the other boards answered some of the same numbers with
    // their own values (zeros for the serial, raw captures 2026-10-17), and a
    // frame of theirs must never overwrite the main board's.
    if(source != MAIN_BOARD) return;
    uint8_t count = p[3];
    size_t  off   = 4;
    for(uint8_t i = 0; i < count; i++) {
      if(off + 3 > len) break;                   // truncated frame
      uint16_t erd  = ((uint16_t)p[off] << 8) | p[off + 1];
      uint8_t  size = p[off + 2];
      off += 3;
      if(off + size > len) break;
      queueErd(erd, p + off, size);              // queue only - see queueErd()
      off += size;
    }
    return;
  }

  // ---- GEA3 ERD response ------------------------------------------------
  //   [0] 0xA1  [1] seq  [2] status  [3] erd_msb  [4] erd_lsb  [5] size  [6..] data
  //   status 0x00 = OK, 0x01 = ERD not supported (no size/data follows).
  // Verified against a capture: A1 7C 00 105C 02 0E10 -> ERD 0x105C, 2 bytes,
  // 0x0E10 = 3600 = 36.00 degF. Replies addressed to US are skipped here - the
  // library completes our read and onErdResult() queues it; only the main
  // board's replies to SOMEONE ELSE (the panel, the WiFi module) are queued from
  // this branch.
  if(p[0] == 0xA1 && len >= 6 && p[2] == 0x00) {
    uint16_t erd  = ((uint16_t)p[3] << 8) | p[4];
    uint8_t  size = p[5];
    if((size_t)6 + size > len) return;            // truncated

    busAlive = true;
    if(dest == srcAddr) return;                   // ours: onErdResult() queues it
    if(source != MAIN_BOARD) return;              // main board only - see the A6 branch

    queueErd(erd, p + 6, size);
    return;
  }
}

static void onBusPacket3(const GEA3::Packet& pk)
{
  handleBusPayload(pk.source(), pk.destination(), pk.payload(), pk.payloadLength());
}

// How a read ended. Plain constants, not an enum: the .ino prototype generator
// puts its prototypes above the file's own type definitions.
// READ_REFUSED (1.121.50): the library did not queue the request (see GEA3.h ReadStatus::refused).
// Not a bus error and not an answer about the ERD: the lane simply tries again next time.
static const uint8_t READ_OK = 0, READ_TIMEOUT = 1, READ_UNSUPPORTED = 2, READ_REFUSED = 3;

static void onErdResult(void* ctx, uint8_t how,
                        const void* value, uint8_t valueSize)
{
  busBusy = false;
  uint16_t erd = (uint16_t)(uintptr_t)ctx;

  if(how == READ_REFUSED) {
    LOG("[BUS] read 0x%04X refused by the library (not queued)\n", erd);
    if(oneShotPending && erd == oneShotErd) {
      oneShotPending = false;
      snprintf(oneShotLine, sizeof(oneShotLine), "%04X:FAIL:refused", erd);
    }
    return;
  }
  if(how != READ_OK) {
    // Only a timeout is a bus error; NOT SUPPORTED is the appliance answering
    // normally about an absent ERD.
    if(how != READ_UNSUPPORTED) busErrors++;
    // A failed erd_read is reported ("ERD:FAIL:..." on diag/erd_found) and closed;
    // loop() publishes the line.
    if(oneShotPending && erd == oneShotErd) {
      oneShotPending = false;
      snprintf(oneShotLine, sizeof(oneShotLine), "%04X:FAIL:%s", erd,
               how == READ_UNSUPPORTED ? "not_supported" : "timeout");
    }
    // Until the bus has answered us once, a failure says nothing about
    // whether the FEATURE exists.
    if(!addrConfirmed) return;
    {
      size_t ci = coreIndexForErd(erd);
      if(ci < CORE_COUNT) coreTried[ci] = true;   // the discovery sweep counts any answer
    }
    // Only the appliance's own NOT SUPPORTED answer counts toward retiring an ERD;
    // a timeout is the bus, not the ERD.
    if(how != READ_UNSUPPORTED) {
      LOG("[BUS] read 0x%04X timed out\n", erd);
      return;
    }

    // Before the CORE branch: 0x122E is a CORE entry, read once, so that branch
    // returns first and never reaches 3 failures.
    if(erd == ERD_ALERTS) alertsPresent = false;
    // (Doors are never read - they are pushed - so no door count here; a door
    // the board does not have reports FF, handled in applyErd().)
    size_t oi = onoffIndexForErd(erd);
    if(oi < ONOFF_COUNT && onoffPresent[oi]) {
      if(++onoffFail[oi] >= ABSENT_AFTER_FAILURES) {
        onoffPresent[oi] = false;
        LOG("[BUS] %s absent\n", ONOFF_ERDS[oi].name);
      }
      return;
    }
    size_t ci = coreIndexForErd(erd);
    if(ci < CORE_COUNT && corePresent[ci]) {
      if(++coreFail[ci] >= ABSENT_AFTER_FAILURES) {
        corePresent[ci] = false;
        retireErd(erd, "not supported");
      }
      return;                        // absent feature, not a bus fault
    }
    size_t gi = diagIndexForErd(erd);
    if(gi < DIAG_COUNT && diagPresent[gi]) {
      if(++diagFail[gi] >= ABSENT_AFTER_FAILURES) {
        diagPresent[gi] = false;
        retireErd(erd, "not supported");
      }
      return;
    }
    size_t si = svcIndexForErd(erd);
    if(si < SVC_COUNT && svcPresent[si]) {
      if(++svcFail[si] >= ABSENT_AFTER_FAILURES) {
        svcPresent[si] = false;
        LOG("[BUS] service value 0x%04X absent - no longer polled\n", erd);
      }
      return;
    }
    LOG("[BUS] 0x%04X not supported\n", erd);
    return;
  }

  if(!busAlive) {
    LOG("[BUS] *** ANSWERED on TX=GPIO%d RX=GPIO%d ***\n", (int)BUS_TX_PIN, (int)BUS_RX_PIN);
  }
  busAlive = true;
  noteAddressWorks();
  {
    size_t ci = coreIndexForErd(erd);
    if(ci < CORE_COUNT) { coreFail[ci] = 0; coreTried[ci] = true; }
    size_t gi = diagIndexForErd(erd);
    if(gi < DIAG_COUNT) diagFail[gi] = 0;
  }

  // fridge/cmd/erd_read: the answer goes to diag/erd_found as "ERD:size:hex"
  // (service_watch.ps1 and HA's fault-log script read it). Only built here; loop()
  // publishes it.
  if(oneShotPending && erd == oneShotErd) {
    oneShotPending = false;
    const uint8_t* sd = (const uint8_t*)value;
    int n = snprintf(oneShotLine, sizeof(oneShotLine), "%04X:%u:", erd, (unsigned)valueSize);
    for(uint8_t i = 0; i < valueSize && n < (int)sizeof(oneShotLine) - 3; i++) {
      n += snprintf(oneShotLine + n, sizeof(oneShotLine) - n, "%02X", sd[i]);
    }
  }

  queueErd(erd, (const uint8_t*)value, valueSize);   // loop() applies it
}

// The library's ReadStatus, mapped onto the three outcomes above.
static void onErdResult3(void* ctx, GEA3::ReadStatus st,
                         const void* value, uint8_t valueSize)
{
  uint8_t how = (st == GEA3::ReadStatus::success)      ? READ_OK
              : (st == GEA3::ReadStatus::notSupported) ? READ_UNSUPPORTED
              : (st == GEA3::ReadStatus::refused)      ? READ_REFUSED
                                                       : READ_TIMEOUT;
  onErdResult(ctx, how, value, valueSize);
}

static void requestErd(uint16_t erd)
{
  busBusy = true;
  busBusyMs = millis();
  // ALWAYS THE MAIN BOARD: every ERD this bridge reads is answered by 0xC0. A
  // broadcast was answered by all four boards, and ~5% of the time a NOT SUPPORTED
  // from another board arrived first (the library takes the first reply).
  uint8_t addr = MAIN_BOARD;
  void*   ctx  = (void*)(uintptr_t)erd;
  // readERDAsync, never readERD: the blocking form spins for up to
  // requestTimeout x (1 + requestRetries) = 1 s here (2.75 s at the library's
  // default 10 retries) on a single unanswered ERD, holding up loop().
  gea3.readERDAsync(addr, erd, ctx, onErdResult3);
}

static void busLoop()
{
  gea3.loop();
}

// Service the stack in a BURST: tiny_stream_uart sends one byte per gea3.loop()
// (an N-byte packet needs N calls), and geaStream hands it one received byte per
// call. So: at least BUS_SERVICE_CALLS calls, and on while bytes are waiting -
// watchdog fed, capped on wall-clock (an unbounded burst once wedged loop()).
// Bytes left at the cap wait in the 1 KB UART buffer for the next pass.
static void busService()
{
  uint32_t svcStart = millis();
  for(uint32_t i = 0; i < BUS_SERVICE_CALLS || Serial1.available() > 0; i++) {
    busLoop();
    if((i & 15) == 15) {
      esp_task_wdt_reset();
      if(millis() - svcStart > BUS_SERVICE_CAP_MS) break;
    }
  }
  esp_task_wdt_reset();
}

// GEA3 SUBSCRIPTIONS (tiny_gea3_erd_api.h): 0xA4 subscribe_all_request (type 0 =
// add, 1 = retain), 0xA5 response, 0xA6 publication, 0xA8 subscription host
// startup. A subscription LAPSES unless retained. GEA3::subscribe() renews it
// itself: a 60 s timer retains it, and it re-retains when the host comes online
// (GEA3.cpp 244-255) - the bridge sends no retain of its own.

// SUBSCRIBE TO THE MAIN BOARD ONLY, at its real address - nothing holds a
// subscription at the broadcast address 0xFF. 0xC0 publishes everything this
// bridge uses (doors and counters, alerts, energy, filter, temperatures,
// presence); 0x03 publishes only values that tick every second, 0x02 repeats
// 0xC0's door states, 0xBF nothing (five captures, 2026-10-17). GE's own
// home-assistant-bridge subscribes to 0xC0 alone too.
// The subscription is what makes the pushes OURS - independent of the fridge's
// WiFi module, and still working when its WiFi is off.
static const uint8_t SUB_ADDRESSES[] = { 0xC0 };
static const size_t  SUB_ADDR_COUNT  = sizeof(SUB_ADDRESSES) / sizeof(SUB_ADDRESSES[0]);

// The subscription handles are KEPT: ErdSubscription::cancel() is the only way to
// end a subscription and stop its 60 s renewal timer (GEA3.h 222-241).
static GEA3::ErdSubscription subHandles[] = {
  GEA3::ErdSubscription(nullptr)
};
static_assert(sizeof(subHandles) / sizeof(subHandles[0]) == sizeof(SUB_ADDRESSES),
              "one handle per subscribed board");

static void cancelSubscriptions()
{
  for(size_t i = 0; i < SUB_ADDR_COUNT; i++) subHandles[i].cancel();   // no-op if never armed
}

// DELIBERATELY EMPTY. GEA3::subscribe() needs a callback, but every publication
// is already decoded and queued by handleBusPayload()'s A6 branch; applying it
// here too would do the work twice, from inside gea3.loop().
static void onSubscribePush(uint16_t erd, const void* value, uint8_t valueSize)
{
  (void)erd; (void)value; (void)valueSize;
}

// One subscription per board in SUB_ADDRESSES, armed once the bus has answered.
// The board pushes every ERD it publishes, so there is no per-ERD arming.
static void subscribeSupervise()
{
  if(!addrConfirmed) return;
  if(otaActive) return;

  if(!subArmed) {
    // Every (re)arm subscribes FRESH ("add"): the library only ever RETAINS after
    // the first add, so a board that dropped us would never be added back.
    // rebindBus() clears subArmed for exactly that.
    cancelSubscriptions();   // never stack a second subscription
    for(size_t i = 0; i < SUB_ADDR_COUNT; i++) {
      subHandles[i] = gea3.subscribe(SUB_ADDRESSES[i], onSubscribePush);
    }
    subArmed   = true;
    subArmedAtMs = millis() ? millis() : 1;
    LOG("[SUB] subscribed to board 0x%02X%s (the library renews every 60 s)\n",
        (unsigned)SUB_ADDRESSES[0], SUB_ADDR_COUNT > 1 ? " and more" : "");
    return;
  }
  // A SUBSCRIPTION THE BOARD HAS DROPPED is never added back by the library: its
  // 60 s timer and its "host came online" handler only RETAIN (GEA3.cpp 244-255).
  // So if nothing addressed to us has arrived for SUB_OURS_WINDOW_MS, and we have
  // been subscribed at least that long, subscribe afresh. The main board pushes to
  // us every minute (0xE102 powered minutes at least), so this never fires while
  // it works. At most once per window: re-arming restarts the clock.
  // (11-20 review A-H1; until 1.121.35 nothing acted on sub_ours going OFF.)
  uint32_t now = millis();
  uint32_t lastPush = lastOurPushMs ? lastOurPushMs : subArmedAtMs;
  if(now - subArmedAtMs >= SUB_OURS_WINDOW_MS && now - lastPush >= SUB_OURS_WINDOW_MS) {
    LOG("[SUB] nothing addressed to us for %lu s - subscribing afresh\n",
        (unsigned long)((now - lastPush) / 1000));
    subArmed = false;
  }
}

// The first successful read: the bus is answering us.
static void noteAddressWorks()
{
  if(!addrConfirmed) {
    addrConfirmed = true;
    rearmErdProbes("bus answered");
  }
}

// THERMISTOR LANE: both coils and the three air thermistors. File scope so the
// probe rotation can skip these five.
static const uint16_t THERM_LANE[] = { 0x1271, 0x126F, 0x1275, 0x1270, 0x12F1 };
static const uint8_t  THERM_COUNT  = sizeof(THERM_LANE) / sizeof(THERM_LANE[0]);
static bool inThermLane(uint16_t erd)
{
  for(uint8_t i = 0; i < THERM_COUNT; i++) if(THERM_LANE[i] == erd) return true;
  return false;
}

// One request per call, in priority order: writes and each write's read-back,
// the thermistor lane, the one-shot starting values, the probe rotation, the
// diag lane, the service lane (1.121.47), then the core list. Absent entries
// cost no bus traffic at all.
// STATIC DIAG ENTRIES (1.121.49). Filter type and model info never change on their own, yet the diag lane
// re-read them every 7.2 min. Each is now read until its value has been PUBLISHED once
// (its shadow is set only after a delivered publish), then skipped. The filter type is
// read again when the filter itself changes: applySvcErd() clears lastFilterType when
// the pushed RFID filter ID (0x12A7) changes. A restart reads both again.
static bool diagStaticDone(size_t i)
{
  if(DIAG_POLL[i] == ERD_FILTER_TYPE) return lastFilterType[0] != '\0';
  if(DIAG_POLL[i] == ERD_MODEL_INFO)  return lastModelInfo[0] != '\0';
  return false;
}

static void pollBus()
{
  if(busBusy) return;                      // rule 4
  if(otaActive) return;                    // never touch the bus mid-flash

  // WRITES GO FIRST: a command from Home Assistant must never wait behind routine
  // reads.
  if(pumpWrites()) return;

  // A write just succeeded - confirm it before anything else (pumpWrites() holds
  // the next queued write until this has gone out).
  if(readBackErd) {
    uint16_t e = readBackErd;
    readBackErd = 0;
    requestErd(e);
    return;
  }

  // THERMISTOR LANE (THERM_LANE above). Five ERDs, one read every 12 s, so
  // each is read every 60 s. Coils feed the DEFROST WATCH (defrostSample()); the
  // three air sensors publish by TEMPERATURE STEP, the two coils by COIL STEP.
  // Coils and air sensors alternate so neither coil waits behind three air reads.
  {
    static uint32_t lastThermMs = 0;
    static uint8_t  thermIdx = 0;
    if(millis() - lastThermMs >= THERM_POLL_MS) {
      lastThermMs = millis();
      requestErd(THERM_LANE[thermIdx]);
      thermIdx = (uint8_t)((thermIdx + 1) % THERM_COUNT);
      return;
    }
  }

  // STARTING VALUES. Doors, switches, counters, alerts, filter and sound level are
  // publish-on-change, so a value that has not moved since boot never announces
  // itself. Clearing subArmed makes subscribeSupervise() cancel and re-ADD the
  // subscription, and an add makes the main board re-send every ERD it publishes
  // (233 in the 2026-10-18 dump); each value still passes the publish-on-change
  // gate. The tracked ERDs that are not published (door times, 0x12AE...) are read
  // by DIAG_POLL instead. Gated on discoveryDone, so every value lands AFTER its
  // config exists; re-armed by rearmStartupProbes() after a lost publish.
  if(bridgeMqttConnected() && discoveryDone &&
     startupDumpPending && subArmed) {
    startupDumpPending = false;
    subArmed = false;                      // subscribeSupervise() re-adds -> dump
    LOGLN("[SUB] fresh subscribe for starting values");
  }

  // PROBE ROTATION. The thermistor probes are the one thing on this appliance that
  // is not pushed - they answer only when asked. One probe per PROBE_POLL_MS,
  // skipping the five THERM_LANE ERDs (read every 60 s there) and the pushed
  // 0x12A0, so each of the other 13 is read about every 4.6 minutes. They feed
  // dashboard tiles and graphs only - no alert.
  if(millis() - lastProbeMs >= PROBE_POLL_MS) {
    lastProbeMs = millis();
    for(size_t n = 0; n < PROBE_COUNT; n++) {
      uint16_t e = PROBE_ERDS[probeIndex];
      probeIndex = (probeIndex + 1) % PROBE_COUNT;
      if(!inThermLane(e) && e != 0x12A0) { requestErd(e); return; }   // 12A0 is pushed
    }
  }

  // Slow lane: filter type, model info (static, not pushed), the door open times,
  // the reset count 0x0700, the defrost clock, fan target and humidity - see
  // DIAG_POLL. Timed, not tick-counted - see DIAG_POLL_MS. The two static entries
  // are skipped once published (diagStaticDone()).
  static uint32_t lastDiagPollMs = 0;
  if(millis() - lastDiagPollMs >= DIAG_POLL_MS) {
    lastDiagPollMs = millis();
    for(size_t n = 0; n < DIAG_COUNT; n++) {
      size_t i = (diagPollIndex + n) % DIAG_COUNT;
      if(diagPresent[i] && !diagStaticDone(i)) {
        diagPollIndex = (i + 1) % DIAG_COUNT;
        requestErd(DIAG_POLL[i]);
        return;
      }
    }
    return;
  }

  // SERVICE LANE (1.121.47): GE's service values that are not pushed, one read
  // every SVC_POLL_MS (see SVC_ERDS). Pushed and absent entries are skipped.
  static uint32_t lastSvcPollMs = 0;
  if(millis() - lastSvcPollMs >= SVC_POLL_MS) {
    lastSvcPollMs = millis();
    for(size_t n = 0; n < SVC_COUNT; n++) {
      size_t i = (svcPollIndex + n) % SVC_COUNT;
      if(!SVC_ERDS[i].pushed && svcPresent[i]) {
        svcPollIndex = (i + 1) % SVC_COUNT;
        requestErd(SVC_ERDS[i].erd);
        return;
      }
    }
  }

  // Doors and switches are NOT polled: the ones that exist are pushed, and the ones
  // that do not would never answer a read.
  // PHASE 1 - ask each CORE_POLL ERD once, so the appliance decides which entities
  // exist. coreTried[] is set on success and failure, so one pass covers every
  // entry; PROBE_WINDOW_MS caps it in case an ERD never answers at all.
  static const uint32_t PROBE_WINDOW_MS = 600000;   // 10 minutes from boot
  if(millis() - bootMs < PROBE_WINDOW_MS) {   // wrap-safe (12-10 audit)
    for(size_t n = 0; n < CORE_COUNT; n++) {
      size_t i = (corePollIndex + n) % CORE_COUNT;
      if(corePresent[i] && !coreTried[i]) {
        corePollIndex = (i + 1) % CORE_COUNT;
        requestErd(CORE_POLL[i]);
        return;
      }
    }
    // (Starting values come from the subscribe dump; this sweep only feeds
    // sweepAttempted(), i.e. when discovery may run.)
  }

  // An idle tick sends nothing: every CORE_POLL value arrives by publication. If
  // the boards ever stop publishing to us, diag/sub_ours goes OFF within 12 min.
}

// ============================================================================
// RADIO CONTROLS
// ============================================================================
// TRANSMIT POWER IS SAVED (1.121.37). Until then it
// was never persisted, so every restart put the radio back to Full and 15 dBm had
// to be re-applied by hand; a restart on 12-06 went unnoticed for two days. The
// chosen option lives in NVS ("txopt") and is applied at EVERY GOT_IP: at boot,
// and after every reconnect (esp_wifi.h: the value is mapped into the
// wifi_country_t max_tx_power, so a country update on connect can overwrite it).
// Since 1.121.39 it is ALSO applied in setup() right after WiFi.mode(), before the
// scan/connect (every software restart since 12-05 browned out in that window).
// Exit: if WiFi stays down 10 min, a saved 11 or 8.5 dBm goes back to 15 dBm
// before the restart (1.121.40; it was Full), so a power too low to hold the
// link cannot lock the bridge out.
// Power save is not a setting: modem sleep is OFF at every boot.
// Both are READ BACK from the radio, never echoed from what was requested.
// TxOpt / TX_OPTS are defined above disc(), so the select is built from them.
static uint8_t txOptSaved = 0;   // index into TX_OPTS, from NVS "txopt"
// WiFi modem sleep is OFF, always:
// Espressif, ESPHome and Tasmota all advise it off for a mains-powered device.
// Nothing in the firmware turns it back on.
// The option the radio's read-back matches, by absolute value (the radio rounds a
// set value down to its table, esp_wifi.h, so allow 2 qdBm). A value matching no
// option gets no label here: HA's select rejects a label it does not list (11-20
// review B-10). publishRadioState() then shows the saved option when the radio is
// capped below it. The radio's max TX power (esp_wifi_get_max_tx_power - the cap,
// not the power of each frame) always goes to diag/wifi_tx_dbm.
static const char* wifiTxLabel(int8_t q)
{
  for(size_t i = 0; i < TX_OPT_COUNT; i++)
    if(abs((int)q - (int)TX_OPTS[i].qdbm) <= 2) return TX_OPTS[i].label;
  return nullptr;
}

// Applies the saved option. Called from setup() before the scan (1.121.39), from
// loop() at every GOT_IP, and by the command. The log line shows the request AND
// the radio's read-back (1.121.42, 12-08 review C-5): after a brownout reset the
// IDF starts the radio at 52 qdBm (phy_init.c), and a request does not lift it
// (boot logs 12-08 and 12-21: 60 asked, ESP_OK, 52 read back). A clean restart does.
static void applyTxOpt(const char* why)
{
  esp_err_t e = esp_wifi_set_max_tx_power(TX_OPTS[txOptSaved].qdbm);
  int8_t q = 0;
  bool rb = esp_wifi_get_max_tx_power(&q) == ESP_OK;
  LOG("[WiFi] tx power -> %s (%d qdBm, %s): %s, radio reads %d qdBm%s\n",
      TX_OPTS[txOptSaved].label, (int)TX_OPTS[txOptSaved].qdbm, why,
      esp_err_to_name(e), (int)q, rb ? "" : " (read failed)");
}

// Publish-on-change, from the radio's own readback.
static void publishRadioState()
{
  static int16_t psShadow = -1;
  static char    txShadow[20] = "";
  if(!WiFi.isConnected()) return;
  wifi_ps_type_t ps = WIFI_PS_NONE;
  if(esp_wifi_get_ps(&ps) == ESP_OK && ps != WIFI_PS_NONE && psShadow != 1) {
    psShadow = 1;                          // log once: something turned modem sleep on
    LOGLN("[WiFi] modem sleep is ON - nothing in this firmware turns it on");
  }
  int8_t q = 0;
  if(esp_wifi_get_max_tx_power(&q) == ESP_OK) {
    const char* lbl = wifiTxLabel(q);
    // 1.121.40 (12-08 review C-2): a read-back matching no option but BELOW the
    // saved one is the radio capping it (after a brownout reset the IDF starts it
    // at 52 qdBm). Show the SETTING then, not the stale label of a past boot; the
    // radio's max is diag/wifi_tx_dbm.
    if(!lbl && q < TX_OPTS[txOptSaved].qdbm) lbl = TX_OPTS[txOptSaved].label;
    if(lbl) publishText("diag/wifi_tx_power", lbl, txShadow, sizeof(txShadow));
    static char dbmShadow[12] = "";
    char dbm[12];
    snprintf(dbm, sizeof(dbm), "%d.%02d", (int)(q / 4), (int)((q % 4) * 25));
    publishText("diag/wifi_tx_dbm", dbm, dbmShadow, sizeof(dbmShadow));
  }
}

// Only the listed options are accepted - a typo cannot set an arbitrary power.
static void setWifiTxPower(const char* body)
{
  for(uint8_t i = 0; i < TX_OPT_COUNT; i++)
    if(strcmp(body, TX_OPTS[i].label) == 0) {
      if(i != txOptSaved) { txOptSaved = i; busPrefs.putUChar("txopt", i); }   // NVS write only on a change
      applyTxOpt("command, saved");
      return;
    }
  LOG("[WiFi] tx power '%s' refused - not an option\n", body);
}

// ============================================================================
// COMMANDS  MQTT in, ERD write out
// ============================================================================

// A whole number from an HA command payload, or false. Accepts "36", "-3" and
// HA's "36.0"; refuses "abc", "", "36.5" and trailing junk (atoi() would turn
// junk into 0 - inside the freezer and sound ranges - and write it).
static bool parseWholeNumber(const char* s, int& out)
{
  char* end = nullptr;
  long v = strtol(s, &end, 10);
  if(end == s) return false;                              // no digits
  if(*end == '.') { end++; while(*end == '0') end++; }      // "36.0" / "36.00"
  while(*end == ' ' || *end == '\r' || *end == '\n') end++;
  if(*end) return false;                                  // fraction or junk
  if(v < -1000 || v > 1000) return false;
  out = (int)v;
  return true;
}

// An ERD number in hex ("105C" or "0x105C"), or false. Nothing but spaces may follow.
// Until 1.121.51 erd_read used sscanf("%x"), which stops at the first bad character:
// "105CZZ" read 0x105C, and "12G4" would have read 0x0012 (forced-failure test 01-01).
static bool parseHexErd(const char* s, uint16_t& out)
{
  if(!isxdigit((unsigned char)s[0])) return false;        // also no sign, no blank
  char* end = nullptr;
  unsigned long v = strtoul(s, &end, 16);                 // too long gives ULONG_MAX
  while(*end == ' ' || *end == '\r' || *end == '\n') end++;
  if(*end || v > 0xFFFF) return false;
  out = (uint16_t)v;
  return true;
}

static void onMqttMessage(char* topic, byte* payload, unsigned int length)
{
  // Wide enough for the longest command, erd_write: 4 hex digits, a colon and up
  // to 23 hex digits (28 characters).
  char body[48];
  size_t blen = length < sizeof(body) - 1 ? length : sizeof(body) - 1;
  memcpy(body, payload, blen);
  body[blen] = '\0';

  const char* slash = strrchr(topic, '/');
  if(!slash) return;
  const char* entity = slash + 1;

  // Nothing is acted on during a flash - a reboot or a bus write landing mid-flash
  // would leave a half-written image. (MQTT is disconnected for a flash, so this
  // is the second line of defence.)
  if(otaActive) {
    LOG("[CMD] %s ignored - OTA in progress\n", entity);
    return;
  }

  bool isOn = (strcasecmp(body, "ON") == 0 || strcmp(body, "1") == 0);
  uint8_t one[4];

  // ON/OFF COMMANDS TAKE ONLY ON / OFF / 1 / 0 (1.121.32). Until then anything that
  // was not ON counted as OFF, so a garbled payload switched a fridge setting off.
  {
    static const char* const ONOFF_CMDS[] = { "raw_sniff", "bus_off", "log_stream",
                                              "dr_enable" };
    bool wantsOnOff = false;
    for(const char* c : ONOFF_CMDS) if(strcmp(entity, c) == 0) wantsOnOff = true;
    for(size_t i = 0; i < ONOFF_COUNT; i++)
      if(ONOFF_ERDS[i].writable && strcmp(entity, ONOFF_ERDS[i].oid) == 0) wantsOnOff = true;
    bool isOff = (strcasecmp(body, "OFF") == 0 || strcmp(body, "0") == 0);
    if(wantsOnOff && !isOn && !isOff) {
      LOG("[CMD] %s: '%s' is not ON or OFF - ignored\n", entity, body);
      return;
    }
  }

  // Radio control - saved in NVS since 1.121.37; see RADIO CONTROLS. (The power-save command went
  // in 1.121.32: modem sleep stays off, no override.)
  if(strcmp(entity, "wifi_tx_power") == 0) {
    setWifiTxPower(body);
    publishRadioState();
    return;
  }

  // on/off switches
  for(size_t i = 0; i < ONOFF_COUNT; i++) {
    if(ONOFF_ERDS[i].writable && strcmp(entity, ONOFF_ERDS[i].oid) == 0) {
      uint16_t target = ONOFF_ERDS[i].wErd ? ONOFF_ERDS[i].wErd
                                           : ONOFF_ERDS[i].erd;
      // Almost every on/off ERD here is a bool: 1 on, 0 off. 0x0004 is an
      // ENUM - 1 = "UI Locked", 2 = "UI Not Locked" - and 0 is not a defined
      // value for it. Sending 0 would be sending nonsense the appliance is
      // entitled to reject or misread.
      if(target == 0x0004) one[0] = isOn ? 0x01 : 0x02;
      else                 one[0] = isOn ? 0x01 : 0x00;
      // Write the REQUEST ERD where the appliance uses a request/response
      // pair; otherwise the state ERD is also the writable one.
      enqueueWrite(target, one, 1);
      return;
    }
  }

  // Setpoints: ONE byte to the REQUEST ERDs 0x1200 / 0x1203; the board applies it
  // and reports the status 0x1202 / 0x1205. The range comes from the appliance's
  // own limits ERDs, not hardcoded.
  if(strcmp(entity, "fresh_food_setpoint") == 0) {
    int v = 0;
    if(!parseWholeNumber(body, v)) { LOGLN("[CMD] fresh food setpoint: not a whole number"); return; }
    if(v < ffMin || v > ffMax) { LOGLN("[CMD] fresh food setpoint out of range"); return; }
    one[0] = (uint8_t)(int8_t)v;
    enqueueWrite(ERD_FF_SETPOINT_REQ, one, 1);
    return;
  }
  if(strcmp(entity, "freezer_setpoint") == 0) {
    int v = 0;
    if(!parseWholeNumber(body, v)) { LOGLN("[CMD] freezer setpoint: not a whole number"); return; }
    if(v < fzMin || v > fzMax) { LOGLN("[CMD] freezer setpoint out of range"); return; }
    one[0] = (uint8_t)(int8_t)v;
    enqueueWrite(ERD_FZ_SETPOINT_REQ, one, 1);
    return;
  }

  // The ice maker is in ONOFF_ERDS, so the generic switch handler covers it.
  // DRAWER MODE writes the request 0x1253 (status 0x1254; the documented 0x1020 is
  // refused): [index, 00, degF x100 BE], where the index is one BELOW the preset
  // table's mode code. The temperature lets the appliance disambiguate.
  if(strcmp(entity, "drawer_mode") == 0) {
    for(size_t i = 0; i < DRAWER_MODE_COUNT; i++) {
      char lbl[24];
      if(strcmp(body, drawerModeLabel(DRAWER_MODES[i], lbl, sizeof(lbl))) == 0) {
        int16_t t100 = (int16_t)(DRAWER_MODES[i].tempF * 100);
        one[0] = (uint8_t)(DRAWER_MODES[i].code - 1);
        one[1] = 0x00;
        one[2] = (uint8_t)(t100 >> 8);
        one[3] = (uint8_t)(t100 & 0xFF);
        enqueueWrite(ERD_DRAWER_SELECT_REQ, one, 4);
        LOG("[CMD] drawer -> %s (idx %u, %d degF) via 0x1253\n",
            DRAWER_MODES[i].label, (unsigned)one[0], (int)DRAWER_MODES[i].tempF);
        return;
      }
    }
    LOGLN("[CMD] unknown drawer mode");
    return;
  }

  // Restarting from HA means nobody touches the board: USB must not be plugged
  // in while the RJ-45 is connected.
  if(strcmp(entity, "reboot") == 0) {
    // With QoS 1 and a kept session, a Restart whose PUBACK never left the board
    // before ESP.restart() would be re-delivered after the next connect - every
    // boot. A re-delivery arrives within seconds of the connect, so ignore it then;
    // the PUBACK still goes out (PubSubClient acks before this runs).
    if(millis() - mqttConnectedAtMs < 30000UL) {
      LOGLN("[CMD] reboot ignored - arrived within 30 s of connecting (re-delivery)");
      return;
    }
    LOGLN("[CMD] reboot requested from Home Assistant");
    bridgeMqttPublish(TOPIC_AVAIL, "offline", true);
    // publish() only hands the bytes to lwIP; the TCP/IP and WiFi tasks send them
    // once this task yields. Until 1.121.43 ESP.restart() followed at once and the
    // message was lost (12-08: HA showed offline only 8 s later). 200 ms gives them
    // the chance to go out - not a guarantee: a lost segment is not retransmitted
    // that fast. Measured 12-10 on 1.121.43: HA showed offline on 1 of 2 restarts,
    // and the broker did NOT publish the Last Will when the new boot took over the
    // client id - so nothing else covers a lost "offline".
    delay(200);
    safeRestart("requested over MQTT");
    return;
  }

  //  troubleshooting, all of it reachable without a serial port

  // fridge/cmd/erd_read  <hex erd>   - one ERD, on demand; the answer lands
  // on diag/erd_found (see onErdResult). Used by service_watch.ps1 and HA's
  // script.fridge_read_fault_log (packages/fridge_fault_log.yaml).
  if(strcmp(entity, "erd_read") == 0) {
    uint16_t e = 0;
    if(!parseHexErd(body, e)) {
      LOGLN("[CMD] erd_read: expected hex ERD");
      return;
    }
    // Refused while bus_off holds: the UART is released, so the read would sit in
    // the library queue holding busBusy.
    if(busHalted) { LOGLN("[CMD] erd_read: bus is off (bus_off), try later"); return; }
    if(busBusy) { LOGLN("[CMD] erd_read: bus busy, try again"); return; }
    oneShotErd     = e;
    oneShotPending = true;
    requestErd(e);
    return;
  }

  if(strcmp(entity, "rediscover") == 0) {
    // Re-send every discovery config now (the "Re-send Discovery" button).
    // Also the bench-commissioning path: with no appliance attached the core
    // sweep never finishes, so discovery would wait for DISCOVERY_GRACE_MS.
    LOGLN("[CMD] re-sending discovery");
    // Cleared first: the pass stores it again only when it is confirmed and the alert
    // mask was known; otherwise the next boot does a full pass and re-prunes.
    busPrefs.putString("discver", "");
    discoveryStart();
    discoveryDone = true;
    return;
  }

  // fridge/cmd/erd_write  <hexErd>:<hexBytes>  e.g. 102A:1216 - a generic ERD write
  // for tests. Deny-listed: 0x0036 (enter Service Mode - every load off, the 3-way
  // valve homed, the damper closed) is refused. Native Mode is never used.
  if(strcmp(entity, "erd_write") == 0) {
    // Anything after the bytes is refused too (1.121.51): the rest of a garbled
    // command must not be dropped and the start of it written.
    unsigned e = 0; char hex[24] = ""; int used = 0;
    if(!isxdigit((unsigned char)body[0]) ||
       sscanf(body, "%x:%23s %n", &e, hex, &used) != 2 || e > 0xFFFF || body[used]) {
      LOGLN("[CMD] erd_write wants <hexErd>:<hexBytes>, e.g. 102A:1216");
      return;
    }
    if(e == 0x0036) {
      LOGLN("[CMD] erd_write REFUSED - 0x0036 stops the appliance cooling");
      return;
    }
    // An odd number of hex digits is refused, not silently cut.
    if(strlen(hex) % 2) { LOGLN("[CMD] erd_write - odd number of hex digits"); return; }
    // And so is any non-hex character: "%2x" stops at one, so "1G34" would parse as
    // 01 34.
    for(size_t i = 0; hex[i]; i++) {
      if(!isxdigit((unsigned char)hex[i])) { LOGLN("[CMD] erd_write - not a hex digit"); return; }
    }
    uint8_t bytes[8]; uint8_t n = 0;
    for(size_t i = 0; hex[i] && hex[i+1] && n < sizeof(bytes); i += 2) {
      unsigned b = 0;
      if(sscanf(hex + i, "%2x", &b) != 1) break;
      bytes[n++] = (uint8_t)b;
    }
    if(!n) { LOGLN("[CMD] erd_write - no bytes parsed"); return; }
    enqueueWrite((uint16_t)e, bytes, n);   // refuses more than 4 bytes
    return;
  }

  // Every frame on the bus, as "seq SRC>DST:len:hex", to fridge/diag/raw_frame
  // (MQTT only - no HA entity). Protocol archaeology: what the panel polls,
  // which ERDs exist, what the factory WiFi module is doing, which
  // publications are addressed to us. OFF by default and off by itself after
  // 5 minutes - it can outrun the broker.
  if(strcmp(entity, "raw_sniff") == 0) {
    // DELIBERATELY NOT PERSISTED: raw capture delivered 34 frames in 25 s and 13 in
    // 12 s (CHANGELOG, before the 1.121.43 receive fix). Persisting it
    // meant one lost OFF left it flooding forever, re-armed on every boot. A
    // diagnostic firehose must be armed deliberately, every time - and it switches
    // itself off after 5 minutes.
    if(isOn && !frameQ) {
      frameQ = (char (*)[FRAMEQ_TEXT])malloc((size_t)FRAMEQ_LEN * FRAMEQ_TEXT);
      frameQHead = 0;
      frameQTail = 0;
      if(!frameQ) { LOGLN("[CMD] raw frame capture: no memory for the queue - stays off"); isOn = false; }
    }
    rawSniff = isOn;
    rawSniffStartedMs = isOn ? (millis() ? millis() : 1) : 0;
    LOG("[CMD] raw frame capture %s\n", rawSniff ? "ON" : "off");
    return;
  }

  // fridge/cmd/bus_off ON  - stop ALL bus activity and release the UART, so an
  // OTA runs on a quiet machine. OFF (or a reboot) resumes; with no flash after
  // it, supervisor() resumes it after OTA_PREP_MS (10 min).
  if(strcmp(entity, "bus_off") == 0) {
    busHalted = isOn;
    if(busHalted) {
      Serial1.end();
      busBusy = false; writeInFlight = false;
      // bus_off halts the BUS and frees the UART interrupt load. It does NOT touch
      // the radio.
      otaPrepMs = millis() ? millis() : 1;   // 0 means "not armed" (11-20 review A-L6)
      LOGLN("[BUS] halted for OTA");
    }
    else {
      otaPrepMs = 0;
      rebindBus();
      LOGLN("[BUS] resumed");
    }
    return;
  }

  if(strcmp(entity, "log_stream") == 0) {
    logStream = isOn;
    LOG("[CMD] MQTT log stream %s\n", logStream ? "on" : "off");
    return;
  }

  if(strcmp(entity, "sound_level") == 0) {
    int v = 0;
    if(!parseWholeNumber(body, v)) { LOGLN("[CMD] sound level: not a whole number"); return; }
    if(v < 0 || v > 2) { LOGLN("[CMD] sound level is 0..2"); return; }
    one[0] = (uint8_t)v;
    enqueueWrite(ERD_SOUND_LEVEL_REQ, one, 1);
    return;
  }
  if(strcmp(entity, "dr_enable") == 0) {
    uint8_t two[2];
    if(isOn) { two[0] = (uint8_t)(drWindowSaved >> 8); two[1] = (uint8_t)drWindowSaved; }
    else     { two[0] = 0; two[1] = 0; }
    // Guard against restoring a window that was never valid. If NVS somehow
    // holds hours above 23, fall back to the factory 18:00-22:00 rather than
    // writing nonsense the appliance would reject.
    if(isOn && (two[0] > 23 || two[1] > 23)) { two[0] = 0x12; two[1] = 0x16; }
    LOG("[CMD] demand response %s -> 0x102A %02u:00-%02u:00\n",
        isOn ? "ON" : "off", (unsigned)two[0], (unsigned)two[1]);
    enqueueWrite(ERD_DR_WINDOW, two, 2);
    return;
  }
  if(strcmp(entity, "recess_brightness") == 0) {
    int v = 0;
    if(!parseWholeNumber(body, v)) { LOGLN("[CMD] recess brightness: not a whole number"); return; }
    if(v < 0)   v = 0;
    if(v > 100) v = 100;
    one[0] = (uint8_t)v;
    enqueueWrite(ERD_RECESS_LT_REQ, one, 1);
    return;
  }
  if(strcmp(entity, "door_alarm_min") == 0) {
    int v = 0;
    if(!parseWholeNumber(body, v)) { LOGLN("[CMD] door alarm delay: not a whole number"); return; }
    if(v < DOOR_ALARM_MIN_MIN) v = DOOR_ALARM_MIN_MIN;
    if(v > DOOR_ALARM_MAX_MIN) v = DOOR_ALARM_MAX_MIN;
    one[0] = (uint8_t)v;
    // Clamped to the range 0x125A advertises. 0 is deliberately NOT allowed:
    // it is untested and may mean "alarm off", and this fridge does not
    // declare the Door Alarm Enable feature - see ERD_DOOR_ALARM_DELAY above.
    // NOTE: 0x1006 "Door Alarms" (plural) is a DIFFERENT thing - an alert
    // bitfield, not this delay setting (and NOT SUPPORTED here).
    enqueueWrite(ERD_DOOR_ALARM_DELAY_REQ, one, 1);
    return;
  }
  if(strcmp(entity, "interior_light") == 0) {
    int v = 0;
    if(!parseWholeNumber(body, v)) { LOGLN("[CMD] interior light: not a whole number"); return; }
    if(v < 0) v = 0; if(v > 100) v = 100;
    one[0] = (uint8_t)v;
    // Write the REQUEST ERD 0x121E (status 0x121F); the documented 0x1024 answers
    // nothing.
    enqueueWrite(ERD_INTERIOR_LT_REQ, one, 1);
    return;
  }


  LOG("[CMD] unhandled entity %s\n", entity);
}

// ============================================================================
// LAST CRASH REPORT
// ============================================================================
// This core saves a crash dump to flash on any panic (sdkconfig
// CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH, ELF format; partition "coredump" at
// 0x3F0000), and a network flash does not touch that partition. At boot the
// summary is read once. After MQTT is up it goes to retained topics:
//   fridge/diag/coredump        reason | task, PC, RA, SP, mcause, mtval | ELF hash
//   fridge/diag/coredump_stack  code addresses in the crashed task's stack, from SP
// A dump that is present but cannot be read puts that text on diag/coredump instead
// (and is not erased). "No dump" is only logged. (diag/coredump_check, read by
// nothing, went in 1.121.43.) Then a read dump is erased, so each crash is
// reported once. The addresses map to source lines with addr2line on the ELF
// whose SHA256 starts with that hash.
static char crashLine[320]  = "";
static char crashStack[320] = "";
static char crashCheck[48]  = "";    // what the check found (log; diag/coredump if unreadable)
static bool crashNote       = false; // a dump is present but unreadable: publish crashCheck
static bool crashPending    = false;
static bool crashReal       = false; // a dump was read: publish it, then erase it
static uint32_t crashSentMs = 0;     // published, erase waits for a broker reply after this

static void readCrashDump()
{
  // IDF 5.5.5 core_dump_flash.c: ESP_ERR_INVALID_SIZE = blank partition (nothing
  // stored - the normal case), ESP_ERR_NOT_FOUND = NO coredump partition at all (a
  // build problem), ESP_ERR_INVALID_CRC = a corrupt dump.
  esp_err_t chk = esp_core_dump_image_check();
  crashPending = true;
  if(chk != ESP_OK) { snprintf(crashCheck, sizeof(crashCheck), "none (%s)", esp_err_to_name(chk)); return; }
  esp_core_dump_summary_t* s = (esp_core_dump_summary_t*)malloc(sizeof(esp_core_dump_summary_t));
  if(!s) { snprintf(crashCheck, sizeof(crashCheck), "dump present, no memory to read it"); crashNote = true; return; }
  char reason[128] = "?";
  esp_core_dump_get_panic_reason(reason, sizeof(reason));
  esp_err_t got = esp_core_dump_get_summary(s);
  if(got == ESP_OK) {
    snprintf(crashLine, sizeof(crashLine),
             "%s | task %.16s pc 0x%08lx ra 0x%08lx sp 0x%08lx mcause 0x%lx mtval 0x%08lx | elf %.16s",
             reason, s->exc_task, (unsigned long)s->exc_pc, (unsigned long)s->ex_info.ra,
             (unsigned long)s->ex_info.sp, (unsigned long)s->ex_info.mcause,
             (unsigned long)s->ex_info.mtval, (const char*)s->app_elf_sha256);
    // Words that point into code (flash 0x42000000-0x427FFFFF, IRAM
    // 0x40380000-0x403DFFFF) are candidate return addresses.
    int n = 0;
    const uint32_t* w = (const uint32_t*)s->exc_bt_info.stackdump;
    uint32_t words = s->exc_bt_info.dump_size / 4;
    for(uint32_t i = 0; i < words && n < (int)sizeof(crashStack) - 10; i++) {
      uint32_t v = w[i];
      bool code = (v >= 0x42000000UL && v < 0x42800000UL) || (v >= 0x40380000UL && v < 0x403E0000UL);
      if(code) n += snprintf(crashStack + n, sizeof(crashStack) - n, "%s%08lx", n ? " " : "", (unsigned long)v);
    }
    crashReal = true;
    snprintf(crashCheck, sizeof(crashCheck), "dump read and reported");
  }
  else { snprintf(crashCheck, sizeof(crashCheck), "dump present, summary failed (%s)", esp_err_to_name(got)); crashNote = true; }
  free(s);
}

// Retried from mqttConnect() and diagnostics() until delivered. The report topics
// are written only when a dump is present (read, or the unreadable dump's text on
// diag/coredump), so a boot with no dump never overwrites them.
// ERASED ONLY AFTER PROOF (11-20 review A-M3): QoS 0 "handed to the socket" is not
// delivery, and the flash copy is the only one. The dump is erased once the broker
// has sent anything after the publish (the same proof as discovery, A-M2); a drop
// before that publishes it again after the reconnect (trackMqttDrop()).
static void publishCrashDump()
{
  if(crashSentMs && lastInboundMs && (int32_t)(lastInboundMs - crashSentMs) > 0) {
    crashSentMs = 0;
    esp_err_t e = esp_core_dump_image_erase();
    LOG("[CRASH] broker answered after the report - dump erased (%s)\n", esp_err_to_name(e));
  }
  if(!crashPending || !bridgeMqttConnected()) return;
  char t[48];
  if(crashReal || crashNote) {
    snprintf(t, sizeof(t), "%s/diag/coredump", TOPIC_ROOT);
    if(!timedPublish(t, crashReal ? crashLine : crashCheck, true)) return;
  }
  if(crashReal) {
    snprintf(t, sizeof(t), "%s/diag/coredump_stack", TOPIC_ROOT);
    if(!timedPublish(t, crashStack, true)) return;
  }
  crashPending = false;
  if(!crashReal) { LOG("[CRASH] %s\n", crashCheck); return; }
  crashSentMs = millis() ? millis() : 1;
  LOG("[CRASH] reported, erased after the broker answers: %s\n", crashLine);
}
// ============================================================================
// DIAGNOSTICS
// ============================================================================

// The reset reason as words for diag/reset_reason: it tells a BROWNOUT from a
// TASK WATCHDOG from a PANIC from a POWER-ON at a glance.
static const char* resetReasonName()
{
  switch(esp_reset_reason()) {
    case ESP_RST_POWERON:  return "power on";
    case ESP_RST_EXT:      return "external pin";
    case ESP_RST_SW:       return "software restart";
    case ESP_RST_PANIC:    return "PANIC / exception";
    case ESP_RST_INT_WDT:  return "interrupt watchdog";
    case ESP_RST_TASK_WDT: return "TASK WATCHDOG - loop() wedged";
    case ESP_RST_WDT:      return "other watchdog";
    case ESP_RST_DEEPSLEEP:return "deep sleep wake";
    case ESP_RST_BROWNOUT: return "BROWNOUT - check bus power";
    case ESP_RST_SDIO:     return "sdio";
    // 1.121.42 (12-08 review C-10): the five this IDF adds (esp_system.h 36-40).
    case ESP_RST_USB:        return "usb";
    case ESP_RST_JTAG:       return "jtag";
    case ESP_RST_EFUSE:      return "efuse error";
    case ESP_RST_PWR_GLITCH: return "POWER GLITCH - check bus power";
    case ESP_RST_CPU_LOCKUP: return "cpu lockup";
    default:               return "unknown";
  }
}

// Blocking read of exactly n bytes, but generous and watchdog-safe: TCP
// backpressure means a slow device is fine, only a genuinely dead peer fails.
static bool otaReadExact(WiFiClient& c, uint8_t* buf, size_t n, uint32_t timeoutMs)
{
  size_t got = 0;
  uint32_t last = millis();
  while(got < n) {
    if(!c.connected() && !c.available()) return false;
    int r = c.available() ? c.read(buf + got, n - got) : 0;
    if(r > 0) { got += r; last = millis(); }
    else {
      if(millis() - last > timeoutMs) return false;
      delay(1);
    }
    esp_task_wdt_reset();
  }
  return true;
}

// Every way out of a TCP flash that did NOT complete: give the bus back (unless
// bus_off holds it); mqttConnect() reconnects MQTT on the next pass.
static void otaAbandon()
{
  bool wasActive = otaActive;
  otaActive = false;
  if(wasActive && !busHalted) rebindBus();
}

// One image, streamed. Runs to completion inside this call, with the bus
// suspended (otaActive, Serial1 ended) and MQTT disconnected once a valid
// header arrives. Header: "FMQO" + 4-byte big-endian length, then the image
// (no password line since 1.121.25).
static void handleTcpOta(WiFiClient& c)
{
  otaActive = true;   // TCP_NODELAY: set on every accepted socket by otaTcp.setNoDelay()
  // The bus stops BEFORE the header read: otaReadExact() blocks loop() for up to
  // 5 s, longer than the 1 KB UART buffer holds (~44 ms), so a running bus would
  // overflow it and lose pushes silently. Stopping it means otaAbandon() re-binds
  // and the re-subscribe recovers everything (12-08 review C-11: a stray
  // connection costs a full re-send; that is the price of not losing data - kept
  // as is).
  Serial1.end();                       // bus completely quiet during a flash
  LOGLN("[OTA] TCP client connected");

  uint8_t hdr[8];
  if(!otaReadExact(c, hdr, 8, 5000) || memcmp(hdr, "FMQO", 4) != 0) {
    c.print("ERR bad magic\n"); c.stop(); otaAbandon();
    LOGLN("[OTA] bad magic"); return;
  }
  uint32_t total = ((uint32_t)hdr[4] << 24) | ((uint32_t)hdr[5] << 16) |
                   ((uint32_t)hdr[6] << 8)  |  (uint32_t)hdr[7];

  // Valid header: MQTT off for the whole flash. The PC keeps streaming into
  // the TCP window meanwhile; it just waits until reading starts below.
  bridgeMqttPauseForFlash();

  if(total < 4096 || !Update.begin(total)) {
    c.print("ERR begin\n"); c.stop(); otaAbandon();
    LOG("[OTA] Update.begin failed for %lu bytes\n", (unsigned long)total);
    return;
  }
  LOG("[OTA] streaming %lu bytes over TCP\n", (unsigned long)total);

  uint8_t buf[1460];
  uint32_t done = 0;
  uint32_t lastData = millis();
  while(done < total) {
    int avail = c.available();
    if(avail > 0) {
      int n = c.read(buf, avail > (int)sizeof(buf) ? (int)sizeof(buf) : avail);
      if(n > 0) {
        if(Update.write(buf, n) != (size_t)n) { LOGLN("[OTA] flash write failed"); break; }
        done += n; lastData = millis();
      }
    }
    else {
      if(!c.connected()) break;
      // 60 s: a bulk transfer over a poor link can go quiet for a long time without
      // being dead. Slow is fine; stalled is not.
      if(millis() - lastData > 60000) { LOGLN("[OTA] stalled 60 s"); break; }
      delay(1);
    }
    esp_task_wdt_reset();
  }

  if(done == total && Update.end(true)) {
    c.print("OK\n"); c.stop();
    LOGLN("[OTA] complete - rebooting");
    // Give "OK" time to leave: NetworkClient::flush() is a no-op in core 3.x.
    // A direct ESP.restart(): nothing may stop a board from booting the image it
    // was just given.
    delay(200);
    ESP.restart();
  }
  else {
    Update.abort();
    c.print("ERR incomplete\n"); c.stop();
    LOG("[OTA] incomplete: %lu of %lu\n", (unsigned long)done, (unsigned long)total);
    otaAbandon();
  }
}

// Single place that (re)binds the bus UART: boot, bus_off OFF, OTA-prep
// expiry and a failed flash all come through here.
static void rebindBus()
{
  Serial1.end();
  // Before begin(), or it is ignored. 1 KB is ~44 ms of bytes at 230400; they
  // wait here until busService() feeds them to the library one at a time.
  Serial1.setRxBufferSize(1024);
  Serial1.begin(BUS_BAUD, SERIAL_8N1, BUS_RX_PIN, BUS_TX_PIN);
  // Stock UART settings (a 1-byte RX threshold at 230400 interrupts every ~43 us
  // and starves loop()). GEA3::begin() is not re-entrant, so the stack is built
  // once; re-binding Serial1 is safe - the library holds the object, not its
  // settings.
  if(!gea3Started) {
    gea3.begin(geaStream, srcAddr, GEA3_REQ_TIMEOUT_MS, GEA3_REQ_RETRIES);
    gea3.onPacketReceived(onBusPacket3);
    gea3Started = true;
  }
  busBusy = false; writeInFlight = false;
  // Every bus resume subscribes FRESH: while the bus was halted no renewal went
  // out, and the library never re-adds a board that dropped us.
  subArmed = false;
  LOG("[BUS] bound TX=GPIO%d RX=GPIO%d @ %lu\n",
      (int)BUS_TX_PIN, (int)BUS_RX_PIN, (unsigned long)BUS_BAUD);
}

// Drains the LOG ring to MQTT (fridge/log) while log_stream is ON and MQTT is up.
// This is the console: the board has no serial connection in service (USB must not
// be plugged in while the RJ-45 is connected), and plugging one in would tie the
// fridge's ground to the laptop's.
// Each line is copied out under the lock, published, and only then removed (unless
// a writer dropped it meanwhile because the ring was full). At most 8 per pass.
static void logFlush()
{
  if(!bridgeMqttConnected()) return;
  if(!logStream) return;   // events go out only while log_stream is ON
  char t[48], line[LOG_LINE_MAX];
  snprintf(t, sizeof(t), "%s/log", TOPIC_ROOT);
  for(uint8_t budget = 8; budget; budget--) {
    portENTER_CRITICAL(&logMux);
    uint8_t tail = logTail;
    bool empty = (tail == logHead);
    if(!empty) memcpy(line, logRing[tail], LOG_LINE_MAX);
    portEXIT_CRITICAL(&logMux);
    if(empty) break;
    if(!timedPublish(t, line, false)) break;   // not retained; HA's history keeps them
    portENTER_CRITICAL(&logMux);
    if(logTail == tail) logTail = (uint8_t)((tail + 1) % LOG_RING_LINES);
    portEXIT_CRITICAL(&logMux);
  }
}

static void diagFlush()
{
  if(!bridgeMqttConnected()) return;
  char t[96];

  if(!diagPending) return;
  // ONE publish per pass, advancing only when it is delivered (these go out right
  // after a boot, when the socket is least trustworthy). diag/last_stage reports
  // prevStageStr, the copy snapshotPrevStage() took at the top of setup().
  bool ok = false;
  switch(diagStep) {
    case 0:
      snprintf(t, sizeof(t), "%s/diag/bus", TOPIC_ROOT);
      ok = publishRaw(t, surveyVerdict);
      break;
    case 1:
      snprintf(t, sizeof(t), "%s/diag/version", TOPIC_ROOT);
      ok = publishRaw(t, DEVICE_SW_VERSION);
      break;
    default:
      snprintf(t, sizeof(t), "%s/diag/last_stage", TOPIC_ROOT);
      ok = publishRaw(t, prevStageStr);
      break;
  }
  if(!ok) return;
  if(++diagStep < 3) return;

  diagStep = 0;
  diagPending = false;
  LOGLN("[DIAG] commissioning info published (retained)");
}

static void diagnostics()
{
  if(!bridgeMqttConnected()) return;
  publishCrashDump();

  static char lastIp[20] = "";
  publishText("diag/ip", WiFi.localIP().toString().c_str(), lastIp, sizeof(lastIp));

  // Reboot diagnostics, on change: they move once per boot. The reconnect and stall
  // counters go out with publishLinkInfo() below.
  static char    lastResetReason[32] = "";
  static int32_t bootCountShadow  = -1;
  publishText("diag/reset_reason", resetReasonStr, lastResetReason, sizeof(lastResetReason));
  publishNum("diag/boot_count", (int32_t)bootCount, bootCountShadow);

  // WiFi signal, sampled every DIAG_MS but PUBLISHED only when it moves
  // RSSI_STEP_DB (it jitters 1-3 dB). WiFi.RSSI() is 0 when not associated - skipped.
  static const int RSSI_STEP_DB = 5;
  static int16_t rssiShadow = UNSET16;
  int16_t rssi = (int16_t)WiFi.RSSI();
  if(rssi < 0 && (rssiShadow == UNSET16 || abs((int)rssi - (int)rssiShadow) >= RSSI_STEP_DB))
    publishNum16("diag/rssi", rssi, rssiShadow);
  static int32_t busErrShadow = -1, writeFailShadow = -1;
  publishNum("diag/bus_errors", (int32_t)busErrors, busErrShadow);
  publishNum("diag/writes_failed", (int32_t)writesFailed, writeFailShadow);
  // CHIP TEMPERATURE (1.121.38; the
  // bridge is now in a case). temperatureRead() (core 3.3.12 esp32-hal-misc.c)
  // installs the IDF sensor for 10..50 C; the driver takes the most accurate
  // predefined range that covers it, on the C3 -10..80 C, error 1 C
  // (esp-idf v5.5 soc/esp32c3/temperature_sensor_periph.c). It is the chip's own
  // die temperature, not the regulator's or the air in the case. Whole degF,
  // published when it moves 2 F (the reading jitters). New object id chip_temp:
  // "chip_temperature" is a retired id.
  static const int CHIP_TEMP_STEP_F = 2;
  static int16_t chipTempShadow = UNSET16;
  float chipC = temperatureRead();
  if(!isnan(chipC)) {
    int16_t chipF = (int16_t)lroundf(chipC * 9.0f / 5.0f + 32.0f);
    if(chipTempShadow == UNSET16 || abs((int)chipF - (int)chipTempShadow) >= CHIP_TEMP_STEP_F)
      publishNum16("diag/chip_temp", chipF, chipTempShadow);
  }
  publishLinkInfo();   // catches a roam with no drop
  publishRadioState();   // power save + TX power, on change
  defrostSeqPump();   // retries an undelivered defrost result
  // Is a board publishing TO US? ON = a publication addressed to this bridge in
  // the last 10 min (see lastOurPushMs). On change only.
  {
    static int16_t subOursShadow = -1;
    bool ours = lastOurPushMs && (millis() - lastOurPushMs < SUB_OURS_WINDOW_MS);
    publishBool("diag/sub_ours", ours, subOursShadow);
  }

  // Memory in KiB, published only when a value moves 5 % AND 2 KiB.
  {
    static int32_t freeSh = -1, lowSh = -1, blockSh = -1;
    int32_t kFree  = (int32_t)(ESP.getFreeHeap() / 1024);
    int32_t kLow   = (int32_t)(ESP.getMinFreeHeap() / 1024);
    int32_t kBlock = (int32_t)(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) / 1024);
    auto moved = [](int32_t v, int32_t sh) {
      int32_t d = v > sh ? v - sh : sh - v;
      return sh < 0 || (d >= 2 && d * 20 >= sh);   // BOTH: >= 2 KiB and >= 5 %
    };
    int32_t s;
    if(moved(kFree,  freeSh))  { s = -1; if(publishNum("diag/heap_free_kib",  kFree,  s)) freeSh  = kFree;  }
    if(moved(kLow,   lowSh))   { s = -1; if(publishNum("diag/heap_low_kib",   kLow,   s)) lowSh   = kLow;   }
    if(moved(kBlock, blockSh)) { s = -1; if(publishNum("diag/heap_block_kib", kBlock, s)) blockSh = kBlock; }
  }

}

// ============================================================================
// WIFI / MQTT
// ============================================================================

// Why the link drops: these record whether WiFi went or only the TCP/MQTT
// session. Written from the WiFi event task, read from loop(): volatile, and
// plain word-sized stores only.
static volatile uint32_t wifiDisconnects = 0;       // diag/wifi_disconnects
static volatile uint16_t wifiLastReason  = 0;       // wifi_err_reason_t
static volatile bool     wifiDroppedSinceMqtt = false;
static volatile bool     wifiGotIpLogPending  = false;   // loop() logs it
static volatile bool     wifiLostIpLogPending = false;   // loop() logs it
static volatile bool     wifiAssocLogPending  = false;   // loop() logs it

// Info-taking signature, so the disconnect REASON is available. This runs in the
// arduino_events task (priority 19, it preempts loop()), so it only sets
// word-sized flags; logWifiEvents() in loop() writes the log lines.
static void onWifiEvent(WiFiEvent_t event, WiFiEventInfo_t info)
{
  if(event == ARDUINO_EVENT_WIFI_STA_GOT_IP) {
    wifiHasIP = true; lastWifiOkMs = millis();
    wifiGotIpLogPending = true;
  }
  else if(event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
    wifiHasIP = false;
    wifiLastReason = info.wifi_sta_disconnected.reason;  // before the count, so the
    wifiDisconnects = wifiDisconnects + 1;   // logger never pairs a new count with an
    wifiDroppedSinceMqtt = true;             // old reason; single writer
  }
  // 1.121.42 (12-08 review C-6): the IP lost while the station stays associated
  // (the DHCP lease not renewed; the IDF posts it 120 s later,
  // CONFIG_ESP_NETIF_IP_LOST_TIMER_INTERVAL). Until now wifiHasIP stayed true, the
  // supervisor kept counting WiFi as up, and only the 30-min MQTT dead-man could
  // restart. Now the 2/5/10-min WiFi ladder runs, as for a disconnect.
  else if(event == ARDUINO_EVENT_WIFI_STA_LOST_IP) {
    wifiHasIP = false;
    wifiLostIpLogPending = true;
  }
  // 1.121.42 (12-08 review C-3 U1): does the saved TX cap survive association?
  // esp_wifi.h says the value lives in the country info, which an AP's country
  // IE can replace on connect. loop() logs the radio's read-back at this point.
  else if(event == ARDUINO_EVENT_WIFI_STA_CONNECTED) {
    wifiAssocLogPending = true;
  }
}

// Runs in loop(), so the WiFi event task itself never writes a log line.
static void logWifiEvents()
{
  static uint32_t loggedDisconnects = 0;
  uint32_t n = wifiDisconnects;
  if(n != loggedDisconnects) {
    LOG("[WiFi] disconnected, reason %u (%lu since boot)\n",
        (unsigned)wifiLastReason, (unsigned long)n);
    loggedDisconnects = n;
  }
  if(wifiAssocLogPending) {
    wifiAssocLogPending = false;
    int8_t q = 0;
    if(esp_wifi_get_max_tx_power(&q) == ESP_OK)
      LOG("[WiFi] associated, radio tx max %d qdBm\n", (int)q);
  }
  if(wifiLostIpLogPending) {
    wifiLostIpLogPending = false;
    LOGLN("[WiFi] IP lost (lease not renewed) - WiFi counted as down");
  }
  if(wifiGotIpLogPending) {
    wifiGotIpLogPending = false;
    LOG("[WiFi] Got IP: %s\n", WiFi.localIP().toString().c_str());
    applyTxOpt("saved, at connect");   // boot and every reconnect - see RADIO CONTROLS
  }
}

// Called at the top of every loop() pass, outside the wifiHasIP gate, so a
// drop is seen even while WiFi is down. Classifies the drop at the moment it
// happens; mqttConnect() publishes it once the link is back (with the outage
// length), because it cannot be published while the link is down.
static char     lastDropStr[176] = "none since boot";   // fits the longest drop line
static uint32_t dropAtMs   = 0;
static char     dropWhy[64] = "";
static int16_t  rssiAtDrop = 0;
static uint32_t silentAtDropMs = 0;   // time since the broker last replied, at the drop
static int16_t  lastRssiSeen = 0;
static char     apSeen[18]   = "?";   // BSSID, sampled with RSSI
static char     apAtDrop[18] = "?";
// Set by mqttConnect() too: a connection that comes up and dies inside one loop() pass was
// not seen as a drop before 1.121.56, so nothing was re-sent for it.
static bool     mqttWasUp = false;
static void trackMqttDrop()
{
  static uint32_t lastRssiMs = 0;
  bool up = bridgeMqttConnected();
  uint32_t now = millis();
  // RSSI and BSSID every 10 s while healthy, so the values from just BEFORE a drop
  // are on hand (they read 0 / nullptr once the link has gone).
  if(up && now - lastRssiMs >= 10000) {
    lastRssiMs = now;
    int16_t r = (int16_t)WiFi.RSSI();
    if(r < 0) lastRssiSeen = r;
    const uint8_t* b = WiFi.BSSID();
    if(b) snprintf(apSeen, sizeof(apSeen), "%02X:%02X:%02X:%02X:%02X:%02X",
                   b[0], b[1], b[2], b[3], b[4], b[5]);
  }
  if(mqttWasUp && !up && mqttPausedForFlash) {
    LOGLN("[MQTT] deliberate disconnect (flash) - not a drop");
  }
  else if(mqttWasUp && !up) {
    dropAtMs   = now ? now : 1;
    // How long the broker had been silent ("offline" counts only from this
    // moment), and arm the re-send of everything published since before its
    // last reply.
    silentAtDropMs = lastInboundMs ? now - lastInboundMs : 0;
    armResend(dropAtMs);
    // The crash report: unproven delivery -> publish it again (A-M3).
    if(crashSentMs && (!lastInboundMs || (int32_t)(lastInboundMs - crashSentMs) <= 0)) {
      crashSentMs  = 0;
      crashPending = true;
      LOGLN("[CRASH] dropped before the broker answered after the report - will re-send");
    }
    rssiAtDrop = lastRssiSeen;
    strncpy(apAtDrop, apSeen, sizeof(apAtDrop) - 1);
    apAtDrop[sizeof(apAtDrop) - 1] = 0;
    if(lastStallMs && now - lastStallMs < 3000)
      snprintf(dropWhy, sizeof(dropWhy), "publish stall, bridge closed socket");
    else if(wifiDroppedSinceMqtt || !WiFi.isConnected())
      snprintf(dropWhy, sizeof(dropWhy), "WiFi lost: %s (%u)",
               WiFi.disconnectReasonName((wifi_err_reason_t)wifiLastReason),
               (unsigned)wifiLastReason);
    else if(bridgeMqttState() == MQTT_CONNECTION_TIMEOUT)
      snprintf(dropWhy, sizeof(dropWhy), "MQTT keepalive timeout, WiFi up");
    else
      snprintf(dropWhy, sizeof(dropWhy), "TCP session lost (state %d), WiFi up",
               bridgeMqttState());
    LOG("[MQTT] DROP: %s, RSSI %d, AP %s\n", dropWhy, (int)rssiAtDrop, apAtDrop);
  }
  mqttWasUp = up;
}


// Logs the driver's beacon-timeout events (counted in onBeaconTimeout()).
static void logBeaconTimeouts()
{
  static uint32_t seen = 0;
  uint32_t bt = beaconTimeouts;
  if(bt != seen) {
    seen = bt;
    LOG("[WiFi] WIFI_EVENT_STA_BEACON_TIMEOUT (%lu since boot)\n", (unsigned long)bt);
  }
}

// Link diagnostics, all publish-on-change. wifi_ap names the mesh node (BSSID),
// the channel and the channel width in use (esp_wifi_get_channel: no secondary
// channel = HT20), so a roam shows up in its history.
static const char* widthName(wifi_second_chan_t s)
{
  return s == WIFI_SECOND_CHAN_NONE ? "HT20" : "HT40";
}
// SENT AGAIN AFTER EVERY CONNECT (1.121.55), changed or not. These values describe a
// drop, so they are written just when the link is bad: a "1" written into a connection
// that then died counted as sent, and nothing repeated it (01-01 15:48: 3 drops, HA kept
// 0). The re-send ring did not cover them then, and never holds last_drop (too long
// for a slot). Same value again = no change in HA; not periodic.
static bool linkInfoStale = false;         // set by mqttConnect()
static void publishLinkInfo()
{
  static char    lastDropShadow[176] = "";   // matches lastDropStr
  static char    lastApShadow[64]    = "";   // BSSID, channel and width
  static int32_t wifiDiscShadow = -1, reconnShadow = -1, stallShadow = -1;
  if(linkInfoStale) {
    linkInfoStale = false;
    lastDropShadow[0] = '\0';
    wifiDiscShadow = reconnShadow = stallShadow = -1;
  }
  publishNum("diag/mqtt_reconnects", (int32_t)mqttReconnects, reconnShadow);
  publishNum("diag/publish_stalls", (int32_t)pubStalls, stallShadow);
  publishText("diag/last_drop", lastDropStr, lastDropShadow, sizeof(lastDropShadow));
  publishNum("diag/wifi_disconnects", (int32_t)wifiDisconnects, wifiDiscShadow);
  if(WiFi.isConnected()) {
    uint8_t primary = 0;
    wifi_second_chan_t second = WIFI_SECOND_CHAN_NONE;
    const char* used = esp_wifi_get_channel(&primary, &second) == ESP_OK ? widthName(second) : "?";
    char ap[64];
    snprintf(ap, sizeof(ap), "%s ch %ld, %s",
             WiFi.BSSIDstr().c_str(), (long)primary, used);
    publishText("diag/wifi_ap", ap, lastApShadow, sizeof(lastApShadow));
  }
}

// The re-send armed by trackMqttDrop() - see RE-SEND AFTER A DROP. 4 values per
// loop pass and only while the socket has room, so it cannot stall a slow link. If the link drops again part-way,
// resendIdx stays put and armResend() keeps the earlier window start.
static void pumpResend()
{
  if(!resendPending || !bridgeMqttConnected() || pubBackoffActive()) return;
  for(uint8_t sent = 0; resendIdx < SENT_SLOTS && sent < 4; resendIdx++) {
    if(!inResendWindow(resendIdx)) continue;
    if(!mqttHasRoom()) return;                    // a slow link: go on next pass
    SentValue& v = sentRing[resendIdx];
    if(!publishRaw(v.topic, v.payload)) return;   // failed: resume here later
    sent++;
    resendTotal++;
  }
  if(resendIdx < SENT_SLOTS) return;
  resendPending = false;
  LOG("[PUB] re-send after drop done: %lu re-sent since boot, %lu too long to keep, "
      "%lu pushed out early\n", (unsigned long)resendTotal,
      (unsigned long)sentSkipped, (unsigned long)sentEvicted);
}

// Ask the main board for a fresh subscribe dump once MQTT is healthy and
// settled, but ONLY if a publish was actually lost - a clean reconnect costs
// nothing. The lost values' shadows never advanced, so the dump re-sends
// exactly those. See rearmStartupProbes() and the STARTING VALUES block.
static void recoverLostState()
{
  if(!pubLost || !discoveryDone || !bridgeMqttConnected() || pubBackoffActive()) return;
  if(millis() - pubLostMs < 2000) return;      // let a flapping link settle
  LOG("[PUB] %lu publishes were lost - asking for a fresh subscribe dump\n",
      (unsigned long)pubLost);
  pubLost = 0;
  rearmStartupProbes();
}

static void mqttConnect()
{
  if(bridgeMqttConnected() || !wifiHasIP) return;
  if(otaActive) return;   // MQTT stays off for the whole flash
  if(millis() - lastMqttTryMs < MQTT_RETRY_MS) return;
  lastMqttTryMs = millis();

  LOGLN("[MQTT] connecting...");
  if(!bridgeMqttConnect()) {
    LOG("[MQTT] failed rc=%d\n", bridgeMqttState());
    return;
  }

  lastMqttOkMs = millis();
  mqttConnectedAtMs = millis();   // Restart guard
  // Count reconnects, NOT the first connect: a jump in mqtt_reconnects with no jump
  // in boot_count is a bare MQTT/WiFi drop; both together = a reboot. The reconnect
  // after a failed flash (a deliberate disconnect) does not count unless a real
  // drop came first.
  if(mqttEverConnected && (!mqttPausedForFlash || dropAtMs)) mqttReconnects++;
  mqttEverConnected = true;
  mqttPausedForFlash = false;
  mqttWasUp = true;

  discoveryResume();   // continue a discovery pass the drop cut short

  timedPublish(TOPIC_AVAIL, "online", true);
  if(!bridgeMqttConnected()) return;   // it stalled and timedPublish() closed the socket

  char sub[64];
  snprintf(sub, sizeof(sub), "%s/#", TOPIC_CMD);
  // A SUBSCRIBE that could not be written would leave every HA command ignored
  // until the next reconnect, so close the socket and reconnect instead.
  if(!bridgeMqttSubscribe(sub)) {
    LOG("[MQTT] subscribe %s FAILED - closing to reconnect\n", sub);
    bridgeMqttDropSocket();
    return;
  }
  LOG("[MQTT] connected, subscribed %s\n", sub);
  publishCrashDump();

  // The drop that just ended, now that it can be reported: one publish per drop
  // (the #n makes each one distinct), nothing on a clean boot.
  if(dropAtMs) {
    // "no broker reply N s" = time since the broker's last reply; the connection
    // may have stalled at any point after it.
    snprintf(lastDropStr, sizeof(lastDropStr),
             "#%lu %s, RSSI %d, no broker reply %lu s, offline %lu s, AP %s",
             (unsigned long)mqttReconnects, dropWhy, (int)rssiAtDrop,
             (unsigned long)(silentAtDropMs / 1000),
             (unsigned long)((millis() - dropAtMs) / 1000), apAtDrop);
    dropAtMs = 0;
    wifiDroppedSinceMqtt = false;
    LOG("[MQTT] last drop: %s\n", lastDropStr);
  }
  linkInfoStale = true;
  publishLinkInfo();
  publishRadioState();   // TX label + actual dBm, after every (re)connect

  // Discovery is deliberately NOT sent here. It waits until we know what
  // this appliance actually has - see maybeSendDiscovery() in loop().
}

// Send discovery once the first sweep has been attempted, or after a grace
// period, so entities are only created for features that actually answered.
static bool sweepAttempted()
{
  for(size_t i = 0; i < CORE_COUNT; i++) if(!coreTried[i]) return false;
  return true;
}

static void maybeSendDiscovery()
{
  if(discoveryDone || discRunning || !bridgeMqttConnected()) return;
  if(!sweepAttempted() && (millis() - bootMs) < DISCOVERY_GRACE_MS) return;

  // PUBLISH DISCOVERY ONCE PER VERSION, NOT EVERY BOOT: the configs are RETAINED,
  // so the broker already replays them to HA. (Republishing every boot froze the
  // loop for ~26 s and broke OTA.)
  {
    char stored[24] = "";
    busPrefs.getString("discver", stored, sizeof(stored));
    if(strcmp(stored, DEVICE_SW_VERSION) == 0) {
      // discoveryDone MUST still be set - it gates the STARTING VALUES block
      // in pollBus(), which gives doors, switches, counters and the filter
      // their values.
      discoveryDone    = true;
      discoverySkipped = true;
      LOGLN("[DISC] skipped - broker already holds this version's configs");
      return;
    }
  }

  // ONE PASS when the alert mask is already known. The boot sweep normally reads
  // 0x122E before this runs, and the pass then declares only the fitted alerts. If the
  // mask arrives later, alertRediscoverPending makes loop() run a second pass.
  discoveryStart();
}

// ============================================================================
// SUPERVISOR
// ============================================================================

// Every restart the firmware decides on goes through here. The log line reaches
// no one: it lands in the RAM log ring and the restart follows at once (and there
// is no Serial since 1.121.43), so after the reboot diag/last_stage ("supervisor")
// is all that tells the cause.
// The boot-loop guard ("degraded mode") was removed in 1.121.33: its counter reset on every boot, so it never counted, and
// it could only block restarts that are 10+ minutes apart - a crash or watchdog
// loop restarts the chip without asking it.
static void safeRestart(const char* why)
{
  LOG("[SUP] restarting: %s\n", why);
  ESP.restart();
}

static void supervisor()
{
  uint32_t now = millis();

  // WiFi ladder - each rung fires ONCE. Rungs 1 and 2 overlap the core's own
  // auto-reconnect (it retries every recoverable reason); rung 3, the restart, is
  // the real safety net.
  if(wifiHasIP) {
    lastWifiOkMs = now;
    wifiRung = 0;
  }
  else {
    // Read once: the WiFi event task writes lastWifiOkMs, and a GOT_IP landing
    // after `now` was read would make an unsigned difference wrap to ~49 days.
    uint32_t okAt = lastWifiOkMs;
    int32_t  down = (int32_t)(now - okAt);
    if(down < 0) down = 0;
    if(down > 600000L && wifiRung < 3) {
      wifiRung = 3;
      // The exit for the saved TX power: a power too low to hold the link must not
      // survive the restart. Since 1.121.40 (12-08 review C-1) it steps back to
      // 15 dBm, not Full: every software restart at Full on 12-08 browned out, and
      // 15 dBm held the link for months. 15 dBm and Full are left as they are.
      if(txOptSaved >= 2) {
        txOptSaved = 1; busPrefs.putUChar("txopt", 1);
        LOGLN("[SUP] saved tx power reset to 15 dBm (WiFi down 10 min)");
      }
      safeRestart("WiFi down 10 min");
    }
    else if(down > 300000L && wifiRung < 2) {
      wifiRung = 2;
      LOGLN("[SUP] WiFi down 5 min - disconnect + begin");
      WiFi.disconnect();
      WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    }
    else if(down > 120000L && wifiRung < 1) {
      wifiRung = 1;
      LOGLN("[SUP] WiFi down 2 min - reconnect");
      WiFi.reconnect();
    }
  }

  //  MQTT dead-man. A wedged TCP stack is indistinguishable from a dead
  // broker at this level, and only one of those is fixable from here.
  if(bridgeMqttConnected()) lastMqttOkMs = now;
  else if(wifiHasIP && (now - lastMqttOkMs > MQTT_DEADMAN_MS)) {
    safeRestart("MQTT unreachable 30 min with WiFi up");
  }

  // Busy timeout: busBusy is cleared by a library callback; if one were ever missed
  // the poll loop would stop silently while loop() kept running. The library
  // always ends a request (read 2026-10-17), so this should never fire.
  if(busBusy && (now - busBusyMs > BUS_BUSY_TIMEOUT_MS)) {
    LOGLN("[BUS] request callback never returned - releasing");
    busBusy = false;
    writeInFlight = false;
    busErrors++;
  }

  // ── Raw capture dead-man: a firehose must never be left running.
  if(rawSniffStartedMs && (now - rawSniffStartedMs > RAW_SNIFF_MAX_MS)) {
    rawSniffStartedMs = 0;
    rawSniff = false;
    LOGLN("[BUS] raw capture auto-off after 5 min - never left running");
  }

  // ── OTA prep expiry: bus_off with no flash after it gives the bus back.
  if(otaPrepMs && !otaActive && (now - otaPrepMs > OTA_PREP_MS)) {
    otaPrepMs = 0;
    busHalted = false;
    rebindBus();
    LOGLN("[OTA] prep expired with no update - bus restored");
  }
}

// ============================================================================
// SETUP / LOOP
// ============================================================================

void setup()
{
  // FIRST, before anything can stamp a stage: copy out what the previous boot
  // was doing when it ended. See snapshotPrevStage().
  snapshotPrevStage();
  esp_log_set_vprintf(idfLogHook);   // ESP-IDF error lines into the event log
  LOG("\n=== FridgeMQTT V%s (XIAO ESP32C3 / FirstBuild GEA3 adapter) ===\n",
      DEVICE_SW_VERSION);
  LOG("[BOOT] previous boot ended in stage: %s\n", prevStageStr);

  for(size_t i = 0; i < DOOR_COUNT; i++)  { doorShadow[i] = -1; doorPresent[i] = true; }
  for(size_t i = 0; i < ONOFF_COUNT; i++) { onoffShadow[i] = -1; onoffPresent[i] = true; onoffFail[i] = 0; }
  for(size_t i = 0; i < ALERT_COUNT; i++) { alertShadow[i] = -1; }
  for(size_t i = 0; i < PROBE_COUNT; i++) probeShadow[i] = UNSET16;
  for(uint8_t i = 0; i < BLOCK_1297_FIELDS; i++) blockShadow[i] = UNSET16;
  for(size_t i = 0; i < COUNTER_COUNT; i++) counterShadow[i] = INT32_MIN;
  for(size_t i = 0; i < CORE_COUNT; i++) { corePresent[i] = true; coreFail[i] = 0; coreTried[i] = false; }
  for(size_t i = 0; i < DIAG_COUNT; i++) { diagPresent[i] = true; diagFail[i] = 0; }
  for(size_t i = 0; i < SVC_COUNT; i++) {
    svcShadow[i] = UNSET16; svcShadow2[i] = UNSET16; svcPresent[i] = true; svcFail[i] = 0;
  }
  bootMs = millis();

  // Hardware watchdog - the only recovery that survives a hang inside code we do
  // not own. This core starts the TWDT before setup() (5 s,
  // CONFIG_ESP_TASK_WDT_INIT=y), so RECONFIGURE it to 30 s.
  esp_task_wdt_config_t wdtCfg = {};
  wdtCfg.timeout_ms = WDT_TIMEOUT_MS;
  wdtCfg.idle_core_mask = 0;
  wdtCfg.trigger_panic = true;
  esp_err_t wdtErr = esp_task_wdt_reconfigure(&wdtCfg);
  esp_err_t wdtAdd = esp_task_wdt_add(NULL);
  LOG("[BOOT] task watchdog %lu ms: configure %s, add loop task %s\n",
      (unsigned long)WDT_TIMEOUT_MS, esp_err_to_name(wdtErr), esp_err_to_name(wdtAdd));

  // LEDs off for good.
  pinMode(LED_HEARTBEAT, OUTPUT); digitalWrite(LED_HEARTBEAT, LOW);
  pinMode(LED_MQTT_PIN,  OUTPUT); digitalWrite(LED_MQTT_PIN,  LOW);
  pinMode(LED_WIFI_PIN,  OUTPUT); digitalWrite(LED_WIFI_PIN,  LOW);

  {
    // If NVS will not open, every get below returns its default and boot_count
    // reads 1 on every boot - say so rather than lie.
    if(!busPrefs.begin("fridgebus", false))
      LOGLN("[BOOT] NVS namespace 'fridgebus' did not open - settings at defaults, boot_count unreliable");
    // Boot bookkeeping: read, increment, store, so the counter survives power loss
    // and a watchdog reset alike and moves by exactly one per boot.
    bootCount = busPrefs.getUShort("bootcnt", 0) + 1;
    busPrefs.putUShort("bootcnt", bootCount);
    snprintf(resetReasonStr, sizeof(resetReasonStr), "%s", resetReasonName());
    LOG("[BOOT] boot #%u, last reset reason: %s\n",
        (unsigned)bootCount, resetReasonStr);
    // The Defrost Delay window (0x102A) the switch restores when turned ON. It must
    // survive a reboot: turning the switch OFF writes 0000, so the hours exist
    // nowhere else.
    drWindowSaved = busPrefs.getUShort("drwin", 0x1216);
    // The defrost event number continues across reboots.
    defrostSeq = busPrefs.getULong("dfseq", 0);
    // Saved transmit power (1.121.37); applied right after WiFi.mode() (1.121.39)
    // and again at every GOT_IP.
    txOptSaved = busPrefs.getUChar("txopt", 0);
    if(txOptSaved >= TX_OPT_COUNT) txOptSaved = 0;
    LOG("[BOOT] saved WiFi tx power: %s\n", TX_OPTS[txOptSaved].label);
    LOG("[BOOT] DR window to restore on enable: %02u:00-%02u:00\n",
        (unsigned)(drWindowSaved >> 8), (unsigned)(drWindowSaved & 0xFF));
    readCrashDump();   // published once MQTT is up - see LAST CRASH REPORT
    rebindBus();
    armDiag();
    // diag/bus ("Detected Bus"). Same text as before, so the entity's
    // history stays continuous.
    snprintf(surveyVerdict, sizeof(surveyVerdict),
             "GEA3 TX=GPIO%d RX=GPIO%d @ %lu src=0x%02X",
             (int)BUS_TX_PIN, (int)BUS_RX_PIN, (unsigned long)BUS_BAUD, (unsigned)srcAddr);
    LOG("[BUS] %s\n", surveyVerdict);
  }

  // Hostname BEFORE mode(): setHostname() only stores the name, and WiFi.mode()
  // applies it to the STA interface (WiFiGeneric.cpp 643).
  WiFi.setHostname(HOSTNAME);
  WiFi.mode(WIFI_STA);
  // WiFi MODEM SLEEP OFF, at every boot, unconditionally.
  // Brownouts are tracked in Fridge/BROWNOUT_FACTS.md; the one firmware measure
  // is the saved TX power applied before the scan, below (1.121.39).
  WiFi.setSleep(false);
  LOGLN("[BOOT] WiFi power save OFF (radio always on)");
  // Saved TX power applied HERE as well, before the scan/connect (1.121.39
  // 12-08). Every software restart since 12-05 browned out 0.65-2.7 s into boot,
  // during the scan/connect, with the radio at its start maximum (20 dBm: sdkconfig
  // CONFIG_ESP_PHY_MAX_WIFI_TX_POWER=20, phy_init_data.c 0x50 = 80 qdBm); the
  // cap only came at GOT_IP (~4 s). esp_wifi.h: valid any time after
  // esp_wifi_start(), which WiFi.mode() above runs. Still re-applied at every
  // GOT_IP, because the value is mapped into the country setting a connect can redo.
  applyTxOpt("saved, before scan");
  // 20 MHz channel (HT20), set after mode() and before begin(). Espressif's Wi-Fi
  // guide for this core's ESP-IDF (v5.5, wifi.rst "Wi-Fi HT20/40"): the C3 station
  // defaults to HT40, and HT20 is recommended when many other Wi-Fi devices are
  // around. The mesh node allows 40 MHz (its beacon, decoded 2026-10-21).
  // STA.cpp 263: WiFi.STA.bandwidth() -> esp_wifi_set_bandwidth(WIFI_IF_STA).
  bool ht20 = WiFi.STA.bandwidth(WIFI_BW_HT20);
  LOG("[BOOT] WiFi bandwidth HT20 %s\n", ht20 ? "set" : "FAILED - running the HT40 default");
  // The driver's beacon-timeout event (see BEACON TIMEOUTS).
  esp_err_t bto = esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_BEACON_TIMEOUT,
                                             onBeaconTimeout, nullptr);
  if(bto != ESP_OK) LOG("[BOOT] beacon-timeout handler FAILED: %s\n", esp_err_to_name(bto));
  WiFi.onEvent(onWifiEvent);
  // Join the STRONGEST node: the default fast scan stops at the first matching AP,
  // so collect every node first (all-channel scan); sorting by RSSI is already the
  // core's default (STA.cpp 239). Set before begin(), which copies it into the
  // station config (STA.cpp 399).
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);     // fire and forget

  bridgeMqttBegin();   // the MQTT layer owns all setup

  lastWifiOkMs = millis();
  LOGLN("[BOOT] setup complete (non-blocking)");
}

void loop()
{
  esp_task_wdt_reset();
  trackMqttDrop();   // outside the wifiHasIP gate on purpose
  logWifiEvents();   // WiFi event lines, written from loop()
  logBeaconTimeouts();

  if(wifiHasIP) {
    if(!otaTcpStarted) { otaTcp.begin(); otaTcp.setNoDelay(true); otaTcpStarted = true;
                         LOGLN("[OTA] TCP stream listener on :3233"); }
    // The only flash path since 1.121.43 (ArduinoOTA removed): push_ota.ps1.
    stage(STAGE_OTA);
    if(!otaActive) { WiFiClient oc = otaTcp.accept();
                     if(oc) handleTcpOta(oc); }
    stage(STAGE_MQTT_CONNECT);
    mqttConnect();
    stage(STAGE_MQTT_LOOP);
    bridgeMqttService();
    noteMqttServiced();
    recoverLostState();   // fresh dump if a publish was lost
    pumpResend();   // re-send what a stalled connection swallowed
  }

  // Apply queued values here, after MQTT was serviced - see queueErd(). Bounded,
  // so a 26-ERD burst cannot monopolise one pass, with the watchdog fed inside
  // the loop (one applyErd() can publish several values). OUTSIDE the WiFi gate
  // since 1.121.30: the answers to our own reads are in this queue now, and the
  // defrost watch must see each coil reading when it arrives, WiFi or not. With
  // MQTT down a publish is refused at once and counted (recoverLostState()).
  stage(STAGE_ERD_APPLY);
  if(oneShotLine[0] && bridgeMqttConnected()) {   // an erd_read answer
    char t[96];
    snprintf(t, sizeof(t), "%s/diag/erd_found", TOPIC_ROOT);
    if(timedPublish(t, oneShotLine, false)) {     // NOT retained - a live stream
      LOG("[READ] %s\n", oneShotLine);
      oneShotLine[0] = '\0';
    }
  }
  for(uint8_t i = 0; i < 8 && erdQTail != erdQHead; i++) {
    ErdQueueEntry& e = erdQ[erdQTail];
    erdRxMs = e.ms;
    applyErd(e.erd, e.data, e.size);
    erdQTail = (uint8_t)((erdQTail + 1) % ERDQ_LEN);
    esp_task_wdt_reset();
  }
  {
    static uint32_t overflowLogged = 0;
    if(erdQOverflow != overflowLogged) {
      overflowLogged = erdQOverflow;
      LOG("[BUS] value queue full: %lu values lost since boot\n", (unsigned long)overflowLogged);
      rearmStartupProbes();   // a lost value is never pushed again by itself: ask for a fresh dump
    }
  }
  presenceTick();   // presence OFF after the hold - see ERD_PRESENCE
  iceRefillTick();  // the ice refill just finished - see ERD_ICE_VALVE
  esp_task_wdt_reset();

  if(wifiHasIP) {
    // The alert mask has just been read for the first time. Boot discovery ran
    // before it existed and declared all 22 alerts; re-run it now so the ones
    // this appliance does not implement are deleted from Home Assistant.
    stage(STAGE_REDISCOVER);
    if(alertRediscoverPending && discoveryDone && !discRunning && bridgeMqttConnected()) {
      alertRediscoverPending = false;
      if(discoverySkipped) {
        LOGLN("[DISC] alert mask learned - configs already current");
      }
      else {
        LOGLN("[DISC] alert mask learned - re-running discovery");
        discoveryStart();
      }
    }

    // Drain captured frames here, where the socket is actually serviceable.
    // One per pass keeps each publish small and lets mqtt.loop() run between
    // them; the return value is CHECKED - an undelivered frame stays queued
    // and is retried next pass.
    stage(STAGE_FRAME_DRAIN);
    if(frameQ && frameQTail != frameQHead && bridgeMqttConnected()) {
      char t[96];
      snprintf(t, sizeof(t), "%s/diag/raw_frame", TOPIC_ROOT);
      if(timedPublish(t, frameQ[frameQTail], false))
        frameQTail = (uint8_t)((frameQTail + 1) % FRAMEQ_LEN);
    }
    // Capture off and every queued frame sent: give the memory back. The bus
    // callback that fills the queue runs in this same task, so nothing races.
    if(frameQ && !rawSniff && frameQTail == frameQHead) { free(frameQ); frameQ = nullptr; }

  }
  // The flash path (handleTcpOta) runs to completion inside
  // one call and clears otaActive on every exit, so this is a second line of
  // defence only (12-08 review C-7; the stall timer that sat in supervisor()
  // could never run and went in 1.121.42).
  if(otaActive) { logFlush(); supervisor(); return; }

  stage(STAGE_DISCOVERY);
  maybeSendDiscovery();
  discoveryStep();
  stage(STAGE_DIAG);
  diagFlush();
  stage(STAGE_LOG_FLUSH);
  logFlush();

  uint32_t now = millis();

  if(busHalted) { /* bus quiesced for OTA - do nothing at all */ }
  else {
    // Issue any request FIRST, then service the stack continuously, so the whole
    // transmit -> receive cycle completes inside this one pass.
    stage(STAGE_POLL_BUS);
    if(now - lastPollMs >= GEA3_POLL_MS) { lastPollMs = now; pollBus(); }

    // See busService() (one call per pass plus a 1 ms yield was 25x slower than
    // the wire).
    stage(STAGE_BUS_LOOP);
    busService();

    subscribeSupervise();
  }

  // Fast for the first three minutes after boot, so the numbers land before
  // any configuration has a chance to wedge; then the normal cadence.
  uint32_t diagGap = (now - bootMs < DIAG_BOOT_WINDOW_MS) ? DIAG_BOOT_FAST_MS
                                                 : (addrConfirmed ? DIAG_MS : 20000);
  // diagnostics() has its own stage stamp, so a wedge in it is named correctly.
  if(now - lastDiagMs >= diagGap) { lastDiagMs = now; stage(STAGE_DIAG_TICK); diagnostics(); }
  stage(STAGE_IDLE);           // the yield + bookkeeping below

  // Hand the CPU back, but never while bytes are still arriving - a yield
  // with a full RX FIFO is how frames get dropped. Without any yield the loop
  // task monopolises the single core, WiFi round trips go to ~800 ms and the
  // MQTT keepalive dies.
  if(Serial1.available() == 0) delay(1);


  stage(STAGE_SUPERVISOR);
  supervisor();
}
