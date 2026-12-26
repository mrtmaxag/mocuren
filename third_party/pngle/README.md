# pngle

MIT-licensed stream-based PNG decoder by kikuchan:
https://github.com/kikuchan/pngle

The vendored copy in `src/pngle.c` / `src/pngle.h` is based on upstream
`master`. Local changes:

* per-image working buffers come from a fixed 12 KiB arena (allocated once in
  PSRAM on ESP32) instead of `calloc`/`free`, so the LCD task does not allocate
  heap memory while decoding and the pool does not consume internal RAM;
* `PNGLE_NO_GAMMA_CORRECTION` is always defined (the dashboard needs no
  gamma lookup table);
* the pngle object itself is allocated once during LCD init.

The decoder uses the `miniz` inflate implementation exported by the ESP32-S3
ROM (`esp_rom/include/miniz.h`); no additional compression library is built.
The upstream licence is in `LICENSE` in this directory.
