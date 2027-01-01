# The fridge's own history log (0xE100-0xE21F)

The main board keeps a fault log and a record of its last 228 compressor runs. GE's
public definitions do not describe it. This map was worked out on one PVD28BYNIFS by
comparing it with Home Assistant history. Reading it is safe; the board does not push most of it.

**Never write to E104, E124 or E13A.** They are probably "clear this log" commands (not tested).

| ERD | Bytes | What it is |
|---|---|---|
| E100 | 12 | the three sizes: 15 fault slots, 10 event slots, 228 run slots |
| E101 | 4 | compressor starts since new |
| E102 | 4 | powered minutes (one tick is about 60.24 s) |
| E103 | 8 | fault log header |
| E105-E113 | 16 | 15 fault records |
| E114-E122 | 189 | 15 snapshots, one per fault record, same order |
| E123 | 8 | event log header |
| E125-E12E | 12 | 10 latest fault events: run, minute, code, 01 = set / 00 = cleared |
| E12F-E138 | 189 | 10 snapshots, one per event |
| E139 | 8 | run log header |
| E13B-E21E | 81 | one record per compressor run |

Fault record: bytes 0-3 run number, 4-7 board minute, 8-9 code, 10-11 count, 12 = 01 while active.

## Run record (81 bytes)

Checked against Home Assistant history for 215 runs. One byte per
temperature, whole deg F, signed.

| Byte | Field | Check |
|---|---|---|
| 0-3 | run number (compressor starts) | counts up by 1 |
| 4-7 | powered minute at the end of the run | |
| 8-9 | run length, minutes | r 1.00 |
| 10-11 | unknown: 0, or 6-31 on 59 of the 99 runs over 40 min and on 1 shorter run | |
| 12 | unknown flag | |
| 13, 14 | kitchen temperature, humidity | 90 % within 0.9 F / 1.1 % |
| 15, 16 | fresh-food set, adjusted set | 36; 33-36 |
| 17, 18, 19 | fresh-food air avg, max, min | within 0.6 / 1.0 / 1.0 F |
| 21, 22 | freezer target (-3 for ice), adjusted | r 0.97, 0.97 |
| 23, 24, 25 | freezer air avg, max, min | within 0.5 / 1.1 / 0.9 F |
| 26, 27, 28 | freezer coil avg, max, min | within 1.0 F avg, 2.3 F min |
| 33-34 | water dispensed, seconds | r 0.96 (38 s = 35, 47 = 45, 151 = 146); one long run read 227 for 402 s |
| 35-36 | crushed ice, seconds | non-zero only with crushed-ice counts, r 0.69 |
| 37-38 | cubed ice, seconds | r 0.81 with the cube counter |
| 39-40, 41-42 | fresh-food / freezer doors open, whole minutes | r 0.74 / 0.78 |
| 43 | freezer defrost heater minutes | r 1.00 |
| 44 | prechill minutes before a defrost (29-30) | the run before every defrost |
| 45-46 | compressor off time before the run, minutes | r 0.96 |
| 47-48 | ice harvests | exact on 205 of 215 runs |
| 50 | flags: 80 always; +08 only in the abnormal-defrost window (12F3) | 1 event |
| 52, 53, 54 | fresh-food coil avg, max, min | within 0.9 F avg, 3.0 F min |
| 58, 59, 60 | drawer avg, max, min | within 0.8 F avg |
| 61, 62 | drawer set 37, adjusted 38-39 | |
| 63, 64, 65 | ice box (12F2) avg, max, min | within 0.7 F avg |
| 66 | ice box target: 2-6 while the freezer target is -3 (making ice), 18-21 when it is 0 | r 0.99 with 0x1291 |
| 72 | fresh-food defrost heater minutes | r 1.00 |
| 75-76 | minutes cooling the fresh food (mode 1) | r 0.97 |
| 77-78 | minutes cooling the freezer (mode 2) | r 1.00 |
| rest | 0, or not worked out (20, 29, 71) | |

Byte 66 is a second, independent sign that 0x12F2 is the ice box thermistor
(the first was Service Mode test 37).

## Snapshot (189 bytes)

First 10 bytes: run, minute, fault code. Then temperatures x100, checked against
HA at five different fault times:

| Offset | Field |
|---|---|
| 10 / 14 | fresh-food air / freezer air |
| 12 / 16 | 300.00 = not fitted |
| 18 | ice box (12F2) |
| 20 / 22 | kitchen temperature / humidity |
| 24 / 26 | fresh-food coil / freezer coil |
| 32 | drawer |
| 36 | ice maker tray (127D) |
| 40-58 | raw sensor readings (they move with the temperatures) |
| 80 / 90 | fresh-food fan actual rpm / target rpm (1600, 1400, 0) |
| 82 / 92 | freezer fan actual / target rpm |
| 84 | condenser fan rpm |
| 124-126 | seconds since the board reset (0x0702) |
| 105 | compressor speed, Hz |
| 111 | 3/4-way valve position: 1 fresh food, 2 freezer, 4 compressor off |

Bytes not listed were not worked out here.
