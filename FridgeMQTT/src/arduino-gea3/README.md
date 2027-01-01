# arduino-gea3, patched copy (kept in the sketch since 2026-11-20)

Copied from the Arduino library arduino-gea3,
which is GE's https://github.com/geappliances/arduino-gea3 at commit 01f9146
(2025-05-27) with ONE change: in GEA3.cpp, begin(), the last argument of
tiny_gea3_interface_init(...) is true (ignore_destination_address) instead of
false, so the bridge also receives frames between the fridge's other boards.

Two more changes since FridgeMQTT 1.121.50 (2027-01-01):
- GEA3.h / GEA3.cpp: ClientFilter. GE's ERD client is fed only frames addressed to
  this client or broadcast, so it no longer ACKs other nodes' publications or takes
  another node's reply for ours. onPacketReceived() still gets every frame.
- ReadStatus::refused / WriteStatus::refused: readERDAsync / writeERDAsync report a
  request the ERD client did not queue at once, instead of never calling back.

The sketch includes it as "src/arduino-gea3/GEA3.h", so the build uses THIS
copy whatever is installed in the IDE's libraries folder. Its own dependencies
(tiny-gea-api, arduino-tiny, tiny-core) still come from the IDE's libraries
folder; see ../../../docs/LIBRARIES.md for what those need.

LICENSE is GE's, copied unchanged.