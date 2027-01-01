# Libraries

Built with the Arduino IDE / arduino-cli, esp32 core 3.3.12, board `XIAO_ESP32C3`.

| Library | Version used | From |
|---|---|---|
| arduino-gea3 | commit 01f9146, patched, **included in the sketch** | github.com/geappliances/arduino-gea3 |
| tiny-gea-api | commit 4fa8fee | github.com/geappliances/tiny-gea-api |
| arduino-tiny | commit 903cc50 | github.com/ryanplusplus/arduino-tiny |
| tiny | commit 3747b6f (7.3.0) | github.com/ryanplusplus/tiny |
| PubSubClient | 2.8 | Library Manager |
| ArduinoJson | 7.4.3 | Library Manager |

Checked against the sources on 2027-01-01. Newer versions exist of `tiny` (bug fixes of 2026-12-22, in
parts this firmware does not use) and of the esp32 core (3.3.13 and 4.0.0). They have not been tried here.

## Installing the three GE / tiny libraries by hand

They are not laid out for the Arduino IDE, so for each one in your `libraries` folder:

1. Copy the headers from `include/` into `src/`.
2. Add a small `library.properties` (name, version, author and so on) so the IDE finds it.
3. Install `tiny` under the folder name `tiny-core`. Library Manager has an unrelated AVR
   library called `tiny` that would overwrite it.
4. In `arduino-tiny`, move `src/tiny_uart.cpp` and `src/tiny_uart1.cpp` out of `src/`:
   they do not compile for the ESP32-C3.

## What was changed in arduino-gea3

See [the README next to the copy](../FridgeMQTT/src/arduino-gea3/README.md). In short: it
hears every frame on the bus, GE's ERD client still gets only the frames meant for the
bridge, and a request the client refuses is reported instead of never answering.
