# Wake-word model partition

`hey_jarvis.tflite` is the pre-trained microWakeWord bring-up model from
[esphome/micro-wake-word-models](https://github.com/esphome/micro-wake-word-models)
(Apache License 2.0). It is used only until the custom wake-word model is
trained.

* File: `hey_jarvis.tflite`
* Size: 52,272 bytes
* SHA-256: `21a7976add39ee24ec96c63d96b7aaa18e24d1d9824b963e451da8feb4b78b77`
* Manifest: `hey_jarvis.json` (v2; probability cutoff 0.97, sliding window 5,
  tensor arena 22,860 bytes)
* Input: INT8 `[1, 3, 40]` (3 x 10 ms slices -> one inference every 30 ms)
* License: Apache 2.0 (see the upstream repository's LICENSE/NOTICE)

The firmware expects the raw TFLite flatbuffer at the start of the `model`
partition (1 MiB offset 0x810000 in `partitions.csv`, size 2 MiB). Flash it with:

```bash
tools/flash_model.sh /dev/ttyUSB0 model/hey_jarvis.tflite
```

`esptool` is bundled with PlatformIO but not on `PATH`; the script finds it,
or use `~/.platformio/packages/tool-esptool/esptool` / `pio pkg exec -p
tool-esptool -- esptool` explicitly. The offset `0x810000` comes from
`partitions.csv`.

For a custom model, replace the file and flash it to the same offset; keep the
manifest values (cutoff/window) in `include/stt_config.h` in sync.
