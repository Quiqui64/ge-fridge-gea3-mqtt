# ERD reference

An ERD is one numbered value on GE's appliance bus. This lists the ones the bridge
uses on a PVD28BYNIFS (main board `0xC0`), what GE calls each and how it was checked.

"GE now" = in GE's current public definitions. "GE 2025" = only in the 2025 version
(GE removed it later; the fork in the README still has it). "unnamed" = no public name
was found; the meaning was measured on one fridge. Ops: r read, w write, p publish, s subscribe.
GE's names and descriptions come from public-appliance-api-documentation (BSD-3-Clause, GE Appliances),
checked row by row on 2027-01-01 against its version of 2026-12-16.

**Do not scan unknown addresses.** Reading through F340-F4FF restarted this fridge's main board four times.

## ERDs the bridge uses

| ERD | Bridge name | GE name | Source | Ops | GE says it is |
|---|---|---|---|---|---|
| 0x0002 |  | Serial Number | GE now | r/p/s | The unique identifier used to individualize an appliance within a group. Unused bytes should be set to 0x00. |
| 0x0004 | Control Lock | Control User Interface Locked | GE now | r/w/p/s | Specifies whether the user interface for the appliance is currently locked, preventing interaction. |
| 0x0009 | Sabbath Mode | Sabbath Mode | GE now | r/w/p/s | Specifies whether Sabbath is being observed. |
| 0x0036 | never written (erd_write refuses it) | Service Mode State Request | GE now | r/w/p/s | Request that an appliance change its service mode state. |
| 0x0037 | Service Mode (read-only) | Service Mode State | GE now | r/p/s | Current service mode state for an appliance. |
| 0x004F | Enhanced Sabbath | Enhanced Sabbath Mode Status | GE now | r/w/p/s | Specifies whether Enhanced Sabbath Mode is active. |
| 0x0700 | Fridge Board Resets | Reset Count | GE now | r/p/s | The number of times a reset has occurred. |
| 0x0701 | GE Reset Reason (source enum + metadata) | Reset Reason | GE now | r/p/s | The reason for the last reset. |
| 0x0902 | writable request | UI Sound Level Request | GE now | r/w/p/s | Used to request the desired sound level from the UI. |
| 0x0903 | state, was 0x000A | UI Sound Level State | GE now | r/p/s | The current sound level setting. |
| 0x1019 |  | Water Filter Type | GE now | r/p/s | The type of water filter in this unit. |
| 0x101D | refrigerator model info | Refrigerator Model | GE now | r/p/s | Used to read unit information such as model, main board application ID, and evaporator/compressor configuration. |
| 0x102A | 0x102A non-zero = DR window active | Defrost Delay | GE 2025 | r/w/p/s | Used to read or write the time window during the day to delay defrost. Legacy ERD that it does not follow Request/Status ERDs' architecture. Data set to 0 in both values means that the feature is not active. |
| 0x105C | i16 degF*100 | Fresh Food Actual Temperature | GE now | r/p/s | The actual temperature of the unit fresh food compartment. |
| 0x105D | i16 degF*100 | Freezer Actual Temperature | GE now | r/p/s | The actual temperature of the unit freezer compartment. |
| 0x105E | drawer temp (display-grade) | Convertible Compartment/Drawer Actual Temperature | GE 2025 | r/p/s | The actual temperature of the unit convertible compartment drawer. |
| 0x1200 | write here (idle 0x7F) | Fresh Food Setpoint Request | GE 2025 | r/w/p/s | Used to request the desired fresh food setpoint temperature. Temperature limits are defined in ERD 1201 |
| 0x1201 |  | Fresh Food Setpoint Range Data | GE 2025 | r/p/s | Used to read the desired fresh food setpoint temperature limits. Data is used to define limits for ERD 0x1200. |
| 0x1202 | status: read / pushed | Fresh Food Setpoint Status | GE 2025 | r/p/s | Used to read the fresh food setpoint temperature status after ERD 1200 is written. |
| 0x1203 | write here (idle 0x7F) | Freezer Setpoint Request | GE 2025 | r/w/p/s | Used to request the desired freezer setpoint temperature. Temperature limits are defined in ERD 1204 |
| 0x1204 |  | Freezer Setpoint Range Data | GE 2025 | r/p/s | Used to read the desired freezer setpoint temperature limits. Data is used to define limits for ERD 0x1204. |
| 0x1205 | status: read / pushed | Freezer Setpoint Status | GE 2025 | r/p/s | Used to read the freezer setpoint temperature status after ERD 1203 is written. |
| 0x120C | Turbo Cool | Turbo Cool Request | GE now | r/w/p/s | Used to request setting turbo cool mode on or off. |
| 0x120D | Turbo Cool | Turbo Cool Status | GE now | r/p/s | Used to respond to turbo cool on off request. |
| 0x120E | Fresh Food Door (Right) | Fresh Food Door 1 Status | GE now | r/p/s | Used to report whether the fresh food door 1 is open or closed |
| 0x120F | Freezer Door | Freezer Door 1 Status | GE now | r/p/s | Used to report whether the freezer door 1 is open or closed |
| 0x1216 | Ice Maker | Ice Maker 1 On Off Request | GE 2025 | r/w/p/s | Used to request setting ice maker 1 on or off. |
| 0x1217 | Ice Maker | Ice Maker 1 On Off Status | GE 2025 | r/p/s | Used to respond to ice maker 1 on off request. |
| 0x121A | Turbo Freeze | Turbo Freeze Request | GE now | r/w/p/s | Used to request setting turbo freeze mode on or off. |
| 0x121B | Turbo Freeze | Turbo Freeze Status | GE now | r/p/s | Used to respond to turbo freeze on off request. |
| 0x121E | writable request | Dimmable Lighting 0 Percent Level Request | GE now | r/w/p/s | Request to set the light level for dimmable lights to a value between 0 and 100 percent. |
| 0x121F | status, was 0x1024 | Dimmable Lighting 0 Percent Level Setting | GE now | r/p/s | The response to a light level percentage request for dimmable lights with the actual percentage setting. |
| 0x1222 | Presence Sensing | Presence Sensing Enable Request | GE now | r/w/p/s | Used to request that presence sensing is enabled or disabled. |
| 0x1223 | Presence Sensing | Presence Sensing Enable Status | GE now | r/p/s | Used to respond to presence sensing enable request. |
| 0x1224 | Recess Light on Approach | Presence Sensed Activates Recess Light Request | GE now | r/w/p/s | Request to enable or disable the dispenser recess light turning on when a presence is sensed. |
| 0x1225 | Recess Light on Approach | Presence Sensed Activates Recess Light Status | GE now | r/p/s | Dispenser recess light turns on when a presence is sensed status. |
| 0x1226 | Presence Sensed | Presence Sensed | GE now | r/p/s | Used to report that a presence is sensed. |
| 0x1227 | Door Alarm | Door Alarm Enable Request | GE now | r/w/p/s | Used to request setting the door alarm enabled or disabled. |
| 0x1228 | Door Alarm | Door Alarm Enable Status | GE now | r/p/s | Used to respond to the door alarm enabled or disabled request. |
| 0x1229 | Nighttime Snack Mode | Night Time Snack Mode Lighting Request | GE now | r/w/p/s | Request to enable or disable night time snack mode. |
| 0x122A | Nighttime Snack Mode | Night Time Snack Mode Lighting Status | GE now | r/p/s | Maximum interior light level is reduced at night when enabled status. |
| 0x122E |  | V2 Refrigeration Notification | GE now | r/p/s | Bit Mapped Refrigerator Alert Notifications |
| 0x1253 | n | Feature Pan Current Mode Request | GE 2025 | r/w/p/s | Request to control the current Feature Pan mode and temperature in degrees Fahrenheit multiplied by 100. |
| 0x1254 | 0x1254: temperature of the selected mode | Feature Pan Current Mode Status | GE 2025 | r/p/s | Response with the current Feature Pan mode and temperature in degrees Fahrenheit multiplied by 100. |
| 0x1255 | Recess Light | Kitchen Illumination Feature Enable Request | GE now | r/w/p/s | Request to enable the kitchen illumination feature. |
| 0x1256 | Recess Light | Kitchen Illumination Feature Enable Status | GE now | r/p/s | Kitchen illumination feature is enabled |
| 0x1258 | writable request | Door Alarm Timer Timeout Request | GE now | r/w/p/s | Used to request the desired time before a door alarm is triggered. Maximum time limits are defined in ERD 125A |
| 0x1259 | Door Alarm Delay | Door Alarm Timer Timeout Status | GE now | r/p/s | Used to read the door alarm timer status after ERD 1258 is written |
| 0x125B | Door-in-Door | Fresh Food Door 3 Status | GE now | r/p/s | Used to report whether the fresh food door 3 is open or closed |
| 0x125C | Fresh Food Door (Left) | Fresh Food Door 2 Status | GE now | r/p/s | Used to report whether the fresh food door 2 is open or closed |
| 0x125D | Convertible Drawer | Convertible Compartment Door 1 Status | GE now | r/p/s | Used to report whether the convertible compartment door 1 is open or closed |
| 0x126D |  |  | unnamed |  | Measured: days since the filter was changed, ticks once a day |
| 0x126E |  | WATER_FILTER_VOLUME_REMAINING_IN_OUNCES_X100 | GE (SmartHQ Service) |  | GE scale oz x100 (12,800/gal); measured: filter volume remaining; with 0x12A3 it sums to a constant (CONFIRMED, 26,300 counts/gal) |
| 0x126F |  | Fresh Food Compartment Filtered Temperature | GE 2025 | r/p/s | Used to report the filtered average temperature from multiple thermistors in the fresh food compartment |
| 0x1270 | freezer_thermistor | Freezer Compartment Filtered Temperature | GE 2025 | r/p/s | Used to report the filtered average temperature from multiple thermistors in the freezer compartment |
| 0x1271 | freezer_evaporator | Freezer Evaporator Filtered Thermistor Temperature | GE 2025 | r/p/s | Used to report the filtered freezer evaporator thermistor temperature |
| 0x1272 |  | Ambient Filtered Thermistor Temperature | GE 2025 | r/p/s | Used to report the filtered ambient thermistor temperature |
| 0x1273 | 0x1273, percent x100 | Ambient Humidity Percent | GE now | r/p/s | Used to report the ambient humidity percentage |
| 0x1275 | ff_evaporator | Fresh Food Evaporator Filtered Thermistor Temperature | GE 2025 | r/p/s | Used to report the filtered fresh food evaporator thermistor temperature |
| 0x1279 | Fresh Food Left Door Openings | Fresh Food Door 2 Opening Counts | GE now | r/p/s | Number of fresh food door 2 openings that have occurred since unit was first powered up |
| 0x127A | Fresh Food Right Door Openings | Fresh Food Door 1 Opening Counts | GE now | r/p/s | Number fo fresh food door 1 openings that have occurred since unit was first powered up |
| 0x127B | Fresh Food Doors Open Time | Total Fresh Food Doors Open Time In Seconds | GE now | r/p/s | Total time any fresh food door has been open since unit was first powered up |
| 0x127C | Freezer Door Openings | Freezer Door 1 Open Counts | GE now | r/p/s | Number of times the freezer door 1 has been opened since the unit was first powered up |
| 0x127D |  | Icemaker1 Filtered Thermistor Temperature | GE 2025 | r/p/s | Used to report the filtered icemaker1 thermistor temperature |
| 0x127F | Cubed Ice Dispenses | Cubed Ice Dispense Counts | GE 2025 | r/p/s | Number of cubed ice dispenses that have occurred since the unit was first powered up |
| 0x1280 | Crushed Ice Dispenses | Crushed Ice Dispense Counts | GE 2025 | r/p/s | Number of crushed ice dispenses that have occurred since the unit was first powered up |
| 0x1281 | Water Dispenses | Water Dispense Counts | GE 2025 | r/p/s | Number of water dispenses that have occurred since the unit was first powered up |
| 0x1282 | AutoFill Dispenses | Autofill Dispense Counts | GE 2025 | r/p/s | Number of autofill dispenses that have occurred since the unit was first powered up |
| 0x1285 | Fresh Food Right Door Open Time | Total Fresh Food Door 1 Open Time In Seconds | GE now | r/p/s | Total time the fresh food door 1 has been open since unit was first powered up |
| 0x1286 | Freezer Door Open Time | Total Freezer Doors 1 Open Time In Seconds | GE now | r/p/s | Total time the freezer door 1 has been open since unit was first powered up |
| 0x1287 | Door-in-Door Open Time | Total Fresh Food Door 3 Time In Seconds | GE now | r/p/s | Total time the fresh food 3 has been open since unit was first powered up |
| 0x1288 | Door-in-Door Openings | Total Fresh Food Door 3 Open Counts | GE now | r/p/s | Number of times the fresh food door 3 has been opened since the unit was first powered up |
| 0x1289 | Fresh Food Left Door Open Time | Total Fresh Food Door 2 Open Time In Seconds | GE now | r/p/s | Total time the fresh food door 2 has been open since unit was first powered up |
| 0x128A | Convertible Drawer Open Time | Total Convertible Compartment Door 1 Open Time In Seconds | GE now | r/p/s | Total time the convertible compartment door 1 has been open since unit was first powered up |
| 0x128B | Convertible Drawer Openings | Total Convertible Compartment Door 1 Open Counts | GE now | r/p/s | Number of times the convertible compartment door 1 has been opened since the unit was first powered up |
| 0x1290 |  | Freezer Adjusted Setpoint (Degrees Fx100) | GE 2025 | r/p/s | Used to report the freezer adjusted setpoint in degrees Fx100 |
| 0x1291 |  | Freezer Resolved Setpoint (Degrees Fx100) | GE 2025 | r/p/s | Used to report the freezer resolved setpoint in degrees Fx100 |
| 0x1292 |  | Freezer Shift (Degrees Fx100) | GE 2025 | r/p/s | Used to report the freezer shift value in degrees Fx100 |
| 0x1295 | 0x1295 raw byte | Grid Determined Cooling Mode | GE 2025 | r/p/s | Used to report the cooling mode that the cooling grid is currently operating in. |
| 0x1296 | 0x1296 raw byte | Grid Determined Cooling Speed | GE 2025 | r/p/s | Used to report the fan speed that the cooling grid is currently setting. |
| 0x1297 | 30-byte block = 15 int16 fields | Fresh Food - Freezer Grid Lines | GE 2025 | r/p/s | Used to report the complete set of grid line temperatures. |
| 0x129E | writable request, 0-100 | Recess Light User Brightness Level Request | GE now | r/w/p/s | Request to set the light level for dispenser light to a value between 0 and 100 percent. |
| 0x129F | brightness setting | Recess Light User Brightness Level Setting | GE now | r/p/s | The response to a recess light brightness level percentage request with the actual percentage setting. |
| 0x12A0 | compressor_speed_level | Compressor Speed in Hz | GE 2025 | r/p/s | Current compressor speed reported from the main board in Hz. |
| 0x12A1 | Icemaker Harvests | Ice Maker 1 Harvest Count | GE 2025 | r/p/s | Used to report the number of successful harvests by ice maker 1 |
| 0x12A6 | 0x12A6 on/off | Freezer Ice Rate Is Active | GE now | r/p/s | Cooling system is running the ice rate algorithm |
| 0x12A9 | Freezer Fan Speed (object id ice_box_fan_speed) | Freezer Evaporator Fan Actual RPM | GE 2025 | r/p/s | Used to read the actual RPM from the freezer evaporator fan feedback. |
| 0x12AB | condenser_fan_speed | Condensor Fan Actual RPM | GE 2025 | r/p/s | Used to read the actual RPM from the condensor fan feedback. |
| 0x12AD | ambient, filtered (probe) | Ambient Window Average Thermistor Temperature | GE 2025 | r/p/s | Used to report the window average ambient thermistor temperature |
| 0x12AE | Defrost Clock | Defrost Timer Value in Seconds | GE 2025 | r/p/s | Used to read the current accumulated time in seconds since the last defrost. |
| 0x12AF | Defrost Clock Target | Defrost target time in minutes between defrosts | GE 2025 | r/p/s | Used to read the time between consecutive defrosts in minutes. |
| 0x12B1 | 0x12B1 on/off | Freezer Abnormal Defrost Flag is Set | GE 2025 | r/p/s | The abnormal freezer defrost flag is currently set |
| 0x12B2 | 0x12B2 raw byte | Defrost State | GE 2025 | r/p/s | Current defrost state of the cooling system. |
| 0x12B3 | 0x12B3 on/off | Defrost Heater State is On | GE 2025 | r/p/s | Returns true when the defrtost heater is on |
| 0x12B4 |  | Fresh Food Adjusted Setpoint (Degrees Fx100) | GE 2025 | r/p/s | Used to report the fresh food adjusted setpoint in degrees Fx100 |
| 0x12B5 |  | Fresh Food Resolved Setpoint (Degrees Fx100) | GE 2025 | r/p/s | Used to report the fresh food resolved setpoint in degrees Fx100 |
| 0x12B6 |  | Fresh Food Shift (Degrees Fx100) | GE 2025 | r/p/s | Used to report the fresh food shift value in degrees Fx100 |
| 0x12D0 | Turbo Cool Cycles | Turbo Cool Cycles Count | GE now | r/p/s | The number of turbo cool cycles that have been run over the lifetime of the unit. |
| 0x12D1 | Turbo Freeze Cycles | Turbo Freeze Cycles Count | GE now | r/p/s | The number of turbo freeze cycles that have been run over the lifetime of the unit. |
| 0x12DE | Ice Refill Size, Ice Refill Time | Ice Maker 1 Water Valve Resolved Vote | GE 2025 | r/p/s | Reports the current ice maker 1 water valve vote. |
| 0x12F1 | drawer_thermistor |  | unnamed |  | Service Mode test 32 (drawer thermistor) matched on the panel in two sessions |
| 0x12F2 |  |  | unnamed |  | Service Mode test 37 (ice box thermistor) match |
| 0x12F4 | 0x12F4 on/off |  | unnamed |  | Measured: fresh-food defrost heater flag; on 2-3 s after stage 3, off when the FF coil passes 44 F (2 of 2; guide 31-9326 p.22) |
| 0xD006 |  | Demand Response Status | GE now | r/w/p/s | This ERD allows you to control and read the current demand response status of the appliance. |
| 0xD030 |  | Appliance Cumulative Energy | GE now | r/p/s | The cumulative energy usage in Wh. The update rate for this ERD is configurable by 0xD014, with the fastest rate being 1 min. This must be stored in NV and must be cumulative across power cycles. |
| 0xE102 | lifetime powered minutes | ServiceDiagnosticsRunTimeInMinutes ("Powered ON Time") | GE (SmartHQ Service) |  | Measured: lifetime powered minutes (one tick = 60.243 s), pushed every minute |
| 0xFC5C | 0xFC5C on/off |  | unnamed |  | Measured: water running at the dispenser; on for 28 of 28 water/AutoFill pours, none of 25 icemaker fills |
| 0xFE9A | 0xFE9A target rpm |  | GE (SmartHQ Service): FF_EVAP_FAN_STATUS, [0] control type, [2-3] target |  | Measured: fresh-food fan target rpm (1400/1600/2000/0), door test 4 of 4 |

## Service values

What GE's technician app reads on this model; names as used in the sketch (`SVC_ERDS`).
The names were found through doitaljosh/navybean-firmware.

| ERD | Name | How it arrives |
|---|---|---|
| 0x123A | Demo Mode | pushed |
| 0x12A5 | Filter Replace Indicator Resets | pushed |
| 0x12D5 | IM (DR) Arm Position Sensor | pushed |
| 0x12D6 | IM (DR) Rake Position Sensor | pushed |
| 0x1277 | Grid Block Number | pushed |
| 0x1215 | Water Filter State | pushed |
| 0x12A7 | Water Filter ID | pushed |
| 0x12A8 | FZ Evap Fan | polled |
| 0x12AA | Condenser Fan | polled |
| 0xFE98 | Ice Cabinet Fan | polled |
| 0xFEBB | FF Evap Fan Actual RPM | polled |
| 0xFEBD | Ice Cabinet Fan Actual RPM | polled |
| 0xFEF7 | Condenser Fan Actual RPM | polled |
| 0xFEF8 | FZ Evap Fan Actual RPM | polled |
| 0xFE87 | IM (DR) Thermistor | polled |
| 0xFECE | Ice Box Thermistor | polled |
| 0xFEE9 | Convertible Compartment Thermistor | polled |
| 0xFEED | FF1 Thermistor | polled |
| 0xFEEE | FZ Thermistor | polled |
| 0xFEEA | FF Evap Thermistor | polled |
| 0xFEEF | FZ Evap Thermistor | polled |
| 0xFE69 | Dispenser Water Valve | polled |
| 0xFE6A | Isolation Valve | polled |
| 0xFE7A | IM Water Valve | polled |
| 0xFE73 | 3/4 Way Valve Position | polled |
| 0xFE85 | Dispenser Cup Switch | polled |
| 0xFE63 | Duct Door | polled |
| 0xFE74 | Auger Motor | polled |
| 0xFE5B | IM (DR) Rake Motor Status | polled |
| 0xFE5C | IM (DR) Mold Heater | polled |
| 0xFE6C | FF Defrost Heater | polled |
| 0xFE6D | FZ Defrost Heater | polled |
| 0xFE90 | FF Defrost | polled |
| 0xFE97 | CD Damper State (raw) | polled |
| 0xFE9B | FF Evap Fan Speed Level (raw) | polled |
| 0xFE9C | FZ Evap Fan Speed Level (raw) | polled |
| 0xFE9D | Condenser Fan Speed Level (raw) | polled |
| 0xFE99 | Ice Cabinet Fan Speed Level (raw) | polled |
| 0xFE92 | Feature Pan Adjusted Setpoint | polled |
| 0xFECB | System Mode (raw) | polled |
| 0xFEFF | Mode Time Remaining | polled |
| 0xFE8B | Sealed System State | polled |
| 0xFE9E | Compressor Speed Level | polled |
| 0xFE8E | Current Sealed System ON Time | polled |
| 0xFE88 | Water Filter Calendar Time Used | polled |
| 0xFE89 | Water Filter Volume Used | polled |
| 0xFE5A | Ice Box Heater | polled |
| 0xFE61 | Door-In-Door Heater | polled |
| 0xFE62 | Vertical Mullion Heater | polled |
| 0xFE6E | CD Compartment Heater | polled |
| 0xFE6F | CD Damper Heater | polled |
| 0xFE71 | IM (DR) Fill Tube Heater | polled |
| 0xFE77 | Recess Heater | polled |
| 0xFE78 | Ice Port Heater | polled |
| 0xFE59 | CD Light PWM | polled |
| 0xFE64 | FZ Light PWM | polled |
| 0xFE67 | FF Light PWM | polled |

## Named by GE, seen moving, not used by the bridge

| ERD | GE name | What it would add | Changes |
|---|---|---|---|
| 1209 | Dispense Request Status | action, selection (water/crushed/cubed/AutoFill), stop reason, ounces | 2,233 |
| 1276 | Compressor Status | compressor on/off (bool) | 206 |
| 1277 | Grid Block Number | which cooling-grid block is active | 3,209 |
| 1278 | Damper Status | damper position in steps (0 / 800 / 1850 seen) | 300 |
| 128C | Isolation Water Valve State | the isolation valve (bool) | 276 |
| 122F | Reason dispensing is inhibited | bits: door open, filter, ice blocked, water blocked | 112 |
| 12D3 | Sound Event Status | which sound the panel played | 6 |
| 12DA / 12DB | Ice Maker 1 Motor Operation State / Action Result | harvest steps; result 6 = motor error | 0 / 200 |
| 12DC | Ice Maker 1 Twist Tray Motor Fault | icemaker motor fault | 0 |
| 12DF | Ice Maker 1 Fill Tube Heater Resolved Vote | fill-tube heater % | 104 |
| 102B | Save Energy Info Indicator | hourly "cloud, save energy data" pulse | 248 |
| 1237 | Water Filter Remaining Usage | percent + days left | 4 |
| 0703 | Program Counter of Last Failed Assertion | board firmware assertion; reads 0 | 0 |

## Watched for changes, no public name

The bridge reports a change in any of these on the "Unnamed ERD Change" sensor. What is known was measured here.

| ERD | What is known |
|---|---|
| 0xF130 | flags: compressor running, ice bucket full, freezer target lowered to make ice |
| 0xE103, 0xE105-0xE113 | the fault log, see [FAULT_AND_RUN_HISTORY.md](FAULT_AND_RUN_HISTORY.md) |
| 0x140C | counts AutoFills that ended with no water level change (fault F0737): 11 of 11 steps in 30 days came in the same second |
| 0x1298, 0x129A | count defrosts |
| 0x1299 | counts abnormal fresh-food defrosts |
| 0x12F3 | abnormal fresh-food defrost flag (seen once) |
| 0x12F5 | minutes the fresh-food defrost heater has run |
| 0x129B-0x129D, 0x12F6-0x12FC | always 0 so far |
| 0x125E, 0x126B, 0x126C, 0x128D, 0x12A4, 0x1400, 0x1401, 0x1405, 0x1406, 0x1416 | unknown; constant or nearly so |
