# ESP32-S3 + INMP441 network audio streamer

Capture mono audio from an INMP441 I2S microphone on an ESP32-S3 (N16R8),
join a Wi-Fi network, and publish the audio in two ways:

* **RTP/UDP multicast** — low latency, any number of receivers on the LAN,
  no receiver IP configured in the firmware.
* **HTTP live WAV** — open one URL in VLC or a browser, no special flags.
  (Unicast/TCP, slightly higher latency.)
* **Speaker playback** — an optional MAX98357A I2S amplifier plays received RTP,
  finite HTTP WAV files from a small local server, and built-in tones. Finite
  files play once and stop at EOF; a dropped HTTP connection resumes with
  `Range`.
* **Round display** — a GC9A01 240×240 RGB565 LCD on SPI2 shows a live
  dashboard (IP, numeric RSSI, idle/listening/playing state) and PNG images
  stored on a 2 MB `images` SPIFFS partition. Images are uploaded, listed and
  deleted through the control server or the web UI.

A small HTTP status page and an on-device SDP file are included.

Краткое руководство на русском языке: [README.ru.md](README.ru.md).

* Audio: 16 kHz, mono, 16-bit PCM (s16le), 20 ms frames — 256 kbit/s payload.
* RTP: L16, payload type 11, multicast `239.255.42.99:5004` by default.
* HTTP: audio on `:8080`; control UI, status, SDP, OTA and speaker endpoints on
  `:8081`.
* Speaker: MAX98357A amp on I2S1 (BCLK 18 / LRC 21 / DIN 47); the mic stays on
  I2S0. Volume and network-source settings are persisted in NVS.
* Firmware: ESP-IDF **6.1** through PlatformIO (`espressif32@8.0.0`).

---

## Hardware

| INMP441 | ESP32-S3 | Note |
| --- | --- | --- |
| VDD | 3V3 | **3.3 V only**, never 5 V |
| GND | GND | common ground |
| L/R | GND | left channel (WS low) → mono |
| SCK | GPIO14 | bit clock (called "SCL" in `task.md`) |
| WS | GPIO16 | word select / LRCK |
| SD | GPIO17 | mic data → ESP32 I2S DIN |

```
INMP441                 ESP32-S3
  VDD  ────────────────  3V3
  GND  ────────────────  GND
  L/R  ────────────────  GND
  SCK  ────────────────  GPIO14
  WS   ────────────────  GPIO16
  SD   ────────────────  GPIO17
```

Notes:

* No MCLK: the INMP441 is an I2S slave and derives its clock from BCLK/WS.
  The ESP32 is the I2S master.
* **Use the "UART" USB port** on the dev kit for flashing and `pio monitor`.
  GPIO19/20 are the ESP32-S3 native USB D-/D+ pins and are left free here, so
  the USB-Serial-JTAG console stays disabled. UART0 (GPIO43/44) is enforced in
  `sdkconfig.defaults`.
* If the module has no decoupling, add 100 nF + 10 µF close to VDD/GND.

### MPU6050 (motion sensor)

| MPU6050 | ESP32-S3 | Note |
| --- | --- | --- |
| VCC | 3V3 | GY-521 boards have an LDO and accept 5 V too |
| GND | GND | common ground |
| SDA | GPIO8 | 400 kHz I²C |
| SCL | GPIO9 | 400 kHz I²C |
| AD0 | GND | address 0x68; tie to 3V3 for 0x69 and set `EYE_MPU_ADDR` |

The GY-521 module already carries 4.7 kΩ pull-ups; the driver also enables the
internal ones. The eye task reads the sensor at 200 Hz and is independent of
the audio path.

### 2× SG90 servos

| Servo | ESP32-S3 | Note |
| --- | --- | --- |
| signal | GPIO4 (servo 1), GPIO5 (servo 2) | 50 Hz, 500–2400 µs |
| V+ | external 5 V | **never** from the 3.3 V regulator |
| GND | common GND | also tie the 5 V supply ground to the ESP32 |

Add a 470–1000 µF electrolytic capacitor across the servo 5 V rail near the
connectors: two SG90s pull ~1.5 A peaks, and that rail sag is what resets the
board or injects noise into the microphone.

### MAX98357A (I2S speaker amplifier)

| MAX98357A | ESP32-S3 | Note |
| --- | --- | --- |
| BCLK | GPIO18 | I2S bit clock |
| LRC | GPIO21 | I2S word select |
| DIN | GPIO47 | I2S data from the ESP32 |
| GAIN / SD | strapped on the module | no GPIO; set gain/mute in hardware |
| VIN | 5 V (or 3.3 V) | separate feed + common ground |
| GND | GND | common ground |
| OUT+/OUT− | 4–8 Ω speaker | mono, no output filter needed |

The amplifier is the second I2S controller (`I2S_NUM_1`); the incoming
microphone keeps I2S0 (`I2S_NUM_AUTO`). Board testing found that a weak 5 V supply made high-volume playback crackle; use a stiff 5 V feed, short
leads and a bulk capacitor near the amp. GPIO47 is the amp data out of the
ESP32; it is not a microphone pin.

### GC9A01 240×240 round LCD (SPI2)

| GC9A01 | ESP32-S3 | Note |
| --- | --- | --- |
| VCC | 3V3 | 3.3 V only |
| GND | GND | common ground |
| SCL / SCK | GPIO12 | SPI clock |
| SDA / MOSI | GPIO13 | SPI data → panel |
| CS | GPIO10 | chip select |
| DC | GPIO11 | data/command |
| RST | GPIO6 | hardware reset, active low |
| BLK / BL | GPIO15 | backlight, LEDC PWM |

There is no MISO; the panel is write-only and the SPI bus is configured with
MISO = -1. The backlight uses LEDC timer 1 / channel 2, leaving timer 0 and
channels 0–1 for the two servos. The 240×240 RGB565 framebuffer is **115,200
bytes** and is allocated once in PSRAM. The SPI panel driver can DMA directly
from PSRAM (`LCD_PSRAM_DMA_DIRECT 1`); if a particular module or PSRAM timing
makes that unreliable, set it to 0 to use internal DMA bounce buffers.

The panel setup uses the standard GC9A01 vendor sequence with BGR colour order
and inversion enabled. If a module shows swapped red/blue or inverted colours,
change `LCD_MADCTL_BGR` or `LCD_INVERT_COLORS` in `include/lcd_config.h`.
The SPI clock defaults to 40 MHz; this is a config constant, not a runtime
setting.

---

## Build and flash

1. List your known networks in [`include/secrets.h`](include/secrets.h),
   highest priority first:

   ```c
   #define WIFI_NETWORK_LIST                \
       {"home-ssid", "home-password"},      \
       {"phone-hotspot", "hotspot-pass"}

   #define WIFI_AP_SSID     "esp32-mic-setup"
   #define WIFI_AP_PASSWORD "esp-setup-123"
   ```

   The device tries each network in turn (10 s per attempt) for three full
   rounds, then switches on the fallback AP `esp32-mic-setup` at
   `http://192.168.4.1`. While the AP is up it scans every 30 s and leaves the
   AP as soon as one of the known networks appears again.

   The file is git-ignored. A template is in
   [`include/secrets.h.example`](include/secrets.h.example). The old single
   `WIFI_SSID` / `WIFI_PASSWORD` form still works.

2. Build and flash:

   ```bash
   pio run -t upload -t monitor
   ```

   (or `pio run` and use your usual upload command). Monitor speed 115200.

   The display firmware adds the **`images`** partition (2 MB SPIFFS at
   `0xA10000`). The partition table cannot be updated by the OTA handler, so
   the first flash after this change must go over USB (`pio run -t upload`).
   A fresh partition is formatted automatically on the first mount. The OTA
   slots, NVS and wake-word `model` partition are unchanged; about 4 MB of the
   16 MB flash remains unassigned for future use.

3. The boot log prints the audio format, RTP destination and the IP address.
   Open `http://<ip>:8081/` for the control UI (orientation, servos, audio,
   screen, system/OTA). The dense text status page moved to `/status`.
   The LCD boots to its status dashboard; an image selected from the UI is
   displayed until another request, but it is not restored after a reboot.

The firmware targets ESP-IDF 6.1, where the legacy `driver/i2s.h` API no
longer exists; the code uses the new `driver/i2s_std.h` driver.

The root `CMakeLists.txt` enables ESP-IDF's `MINIMAL_BUILD`, so only `main`
and the components it needs are compiled. This keeps clean builds shorter on
slow machines; after the first build, only changed files are recompiled.

> If your PlatformIO core directory is read-only (for example in a sandbox),
> point `PLATFORMIO_CORE_DIR` at a writable directory that contains symlinks
> to the installed `platforms/` and `packages/`, and run the `pio` binary from
> `~/.platformio/penv/bin/`.

---

## Configuration

Capture and outbound-network settings are in
[`include/app_config.h`](include/app_config.h); speaker playback is configured
in [`include/speaker_config.h`](include/speaker_config.h) (table below). The
microphone settings are:

| Setting | Default | Meaning |
| --- | --- | --- |
| `MIC_PIN_BCLK/WS/SD` | 14 / 16 / 17 | I2S wiring |
| `MIC_SLOT_INDEX` | 0 | 0 = left slot (L/R→GND), 1 = right slot (L/R→3V3) |
| `AUDIO_SAMPLE_RATE_HZ` | 16000 | sample rate |
| `AUDIO_FRAME_MS` | 20 | RTP packet duration |
| `STREAM_DEST_IP` | `239.255.42.99` | multicast group or receiver IP |
| `STREAM_DEST_PORT` | 5004 | RTP UDP port |
| `RTP_PAYLOAD_TYPE` | 11 | L16 mono |
| `HTTP_AUDIO_PORT` | 8080 | live WAV |
| `HTTP_CONTROL_PORT` | 8081 | status/SDP |
| `RTP_QUEUE_DEPTH` | 16 | 320 ms of RTP buffering |
| `HTTP_QUEUE_DEPTH` | 8 | 160 ms of HTTP buffering |
| `MIC_RAW_SHIFT` | 16 | 24-in-32-bit alignment → s16 |
| `MIC_GAIN` | 8 | saturating digital gain (1 = off, 8 = +18 dB) |

The INMP441's 24-bit word is followed by 8 floating bits, so `raw[0]` can read
`-1` (`0xFFFFFFFF`) in silence; only the top 24 bits are meaningful. If the
microphone feels quiet, `MIC_GAIN` is the intended adjustment: start at 8
(+18 dB) and lower it if loud speech clips.

The 20 ms frame is tuned for 16 kHz. If you raise `AUDIO_SAMPLE_RATE_HZ`,
reduce `AUDIO_FRAME_MS` as well so one RTP packet stays below the Ethernet
MTU (a static assert in `rtp_stream.c` enforces this; 10 ms works up to
48 kHz).

To use unicast instead of multicast, put an override in `secrets.h`:

```c
#define STREAM_DEST_IP   "192.168.1.100"
#define STREAM_DEST_PORT 5004
```

Then regenerate `tools/stream.sdp` (or use the on-device
`http://<ip>:8081/stream.sdp`, which always reflects the compiled settings).

### Speaker settings

`include/speaker_config.h` controls the amp, jitter ring, tones and network
sources:

| Setting | Default | Meaning |
| --- | --- | --- |
| `SPK_ENABLE` | 1 | compile in the speaker driver and network source |
| `SPK_PIN_BCLK` / `SPK_PIN_LRCK` / `SPK_PIN_DIN` | 18 / 21 / 47 | I2S1 TX to the amplifier |
| `SPK_START_MS` / `SPK_TARGET_MS` / `SPK_MAX_MS` | 300 / 300 / 600 | start depth, steady target and over-latency trim threshold |
| `SPK_RING_SAMPLES` | 16384 (1 s) | jitter ring capacity, in `include/spk_ring.h` |
| `SPK_VOL_DEFAULT` | 40 | boot volume (0–100); NVS `spk/vol` overrides it |
| `SPK_DEFAULT_URL` | `""` | optional compile-time full-URL fallback |
| `SPK_DEFAULT_BASE_URL` | `""` | optional media-server root for play-by-name |
| `SPK_RTP_GROUP` / `SPK_RTP_PORT` | 239.255.42.99 / 5004 | RTP/UDP receiver address |
| `SPK_HTTP_TIMEOUT_MS` | 1000 | connect/read timeout for the WAV client |
| `SPK_HTTP_RECONNECT_MIN_MS` / `SPK_HTTP_RECONNECT_MAX_MS` | 1000 / 30000 | backoff while the source stays armed |

Runtime values are in NVS namespace `spk`: `vol` (written 2 s after the last
change), `url`, `base`, `grp` and `port` (written only when the value changes).
The 5 s stats suffix is `spk=<state>/<source>/<vol>/<under>/<over>`.

### Display settings

`include/lcd_config.h` controls the panel, framebuffer and image store:

| Setting | Default | Meaning |
| --- | --- | --- |
| `LCD_PIN_SCLK` / `MOSI` / `CS` / `DC` / `RST` / `BL` | 12 / 13 / 10 / 11 / 6 / 15 | GC9A01 wiring |
| `LCD_SPI_CLOCK_HZ` | 40 MHz | SPI panel clock |
| `LCD_PSRAM_DMA_DIRECT` | 1 | DMA directly from the PSRAM framebuffer |
| `LCD_MADCTL_BGR` / `LCD_INVERT_COLORS` | 1 / 1 | panel colour order / inversion |
| `LCD_BL_DEFAULT` | 100 | boot backlight brightness (0–100); NVS `lcd/bright` overrides |
| `LCD_BL_INVERT` | 0 | 1 if the module's BLK pin is active low |
| `LCD_DEFAULT_ROTATION` | 0 | 0–3; NVS `lcd/rot` overrides |
| `LCD_IMG_MAX_BYTES` | 512 KiB | upload limit per PNG |
| `LCD_IMG_NAME_MAX` | 26 | maximum file-name characters including `.png` |
| `LCD_STATUS_PERIOD_MS` | 1000 | dashboard refresh interval while it is on screen |

The framebuffer is allocated in PSRAM; `pngle`'s one-time decoder object is
allocated during LCD init and its per-image working buffers come from a fixed
12 KiB PSRAM arena, so displaying an image does not allocate heap memory.
Runtime display values are stored in NVS namespace `lcd`: `bright` (0–100)
and `rot` (0–3). The image files themselves live on the 2 MB `images` SPIFFS
partition mounted at `/img`.

### Flash / board options

`board_build.flash_size` and `board_upload.flash_size` are set to 16 MB, and
`sdkconfig.defaults` selects `CONFIG_ESPTOOLPY_FLASHSIZE_16MB`. The stock
`esp32-s3-devkitc-1` board definition is the 8 MB/N8 variant, hence the
overrides. Octal PSRAM is enabled in `sdkconfig.defaults`; the STT ring and
utterance buffers live there.

The build uses a custom `partitions.csv`: two 4 MB OTA app slots, a 2 MB
`model` partition for the wake-word TFLite model, and the 2 MB `images`
SPIFFS partition. The app is currently ~1.36 MB, well inside 4 MB.

The CPU runs at **240 MHz** (`CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_240` in
`sdkconfig.defaults`). ESP-IDF defaults the S3 to 160 MHz; PlatformIO's
`board_build.f_cpu` only applies to the Arduino framework, so the sdkconfig
symbol is what actually sets it. The boot log should say
`cpu_start: cpu freq: 240000000 Hz`.

---

## Receiving

Find the IP on the serial console or at `http://<ip>:8081/`.

### VLC, easiest: HTTP WAV

Open **Media → Open Network Stream…** and enter:

```
http://<esp-ip>:8080/audio.wav
```

or from a terminal:

```bash
tools/play_http.sh <esp-ip>
# equivalent to: vlc --network-caching=200 http://<esp-ip>:8080/audio.wav
```

No flags are needed; VLC detects a WAV stream at 16 kHz mono.

### VLC, low latency: RTP + SDP

```bash
tools/play_vlc.sh
# equivalent to:
vlc --demux=avformat --network-caching=200 tools/stream.sdp
```

VLC 3.0.x mis-detects standalone `.sdp` files with its default demuxer
(it can end up with "nothing to play"), so `--demux=avformat` is used here.
The HTTP WAV endpoint is the alternative when you want zero flags.

You can also fetch the SDP from the device:

```
http://<esp-ip>:8081/stream.sdp
```

### ffplay / ffmpeg

```bash
ffplay -protocol_whitelist file,udp,rtp -fflags nobuffer tools/stream.sdp

# record 30 s to WAV (optional third arg: a different SDP)
tools/record.sh capture.wav 30
# or
ffmpeg -protocol_whitelist file,udp,rtp -i tools/stream.sdp \
       -t 30 -ac 1 -ar 16000 capture.wav
```

### Python recorder (no ffmpeg required)

```bash
python3 tools/rtp_record.py --seconds 10 --output capture.wav
```

It joins the multicast group, strips RTP headers, converts L16 big-endian to
little-endian, and inserts silence for lost packets.

### Test the receiver before the hardware is ready

```bash
# terminal 1: synthetic 440 Hz stream for a local SDP
python3 tools/rtp_send_test.py --dest 127.0.0.1 --seconds 10 --sdp /tmp/test.sdp

# terminal 2
ffmpeg -protocol_whitelist file,udp,rtp -i /tmp/test.sdp -t 5 test.wav
vlc --demux=avformat /tmp/test.sdp
python3 tools/rtp_record.py --unicast --seconds 5 --output test.wav
```

---

## Speaker playback (MAX98357A)

The amplifier is compiled in by default (`SPK_ENABLE 1`). It plays:

* **RTP/UDP L16** — `/speaker/play?src=rtp` arms the receiver on the configured
  group/port (default `239.255.42.99:5004`, payload type 11); unicast to the
  device IP works too. The same format the firmware's own sender uses, so a
  second board can play the first board's microphone.
* **Finite HTTP WAV files** — `/speaker/play?src=http&url=http://...` or by name
  against a media-server base, `/speaker/play?src=http&name=F.wav`.
* Built-in boot chime, wake beep and `/speaker/beep` test tones; a tone cuts
  into a stream and playback resumes after it.

A file must be PCM (or `WAVE_FORMAT_EXTENSIBLE` PCM) at 16 kHz, mono, 16-bit.
It plays **once**: the client stops at the end of the WAV `data` chunk, plays
out the buffer already in the ring, then returns to `source:"none"`,
`state:"idle"`. It does not loop or reconnect at EOF. A final block shorter than
20 ms is padded to a whole speaker chunk.

If the TCP connection really breaks mid-file, the HTTP source stays active and
reconnects with `Range: bytes=<offset>-`, continuing from the last complete
block; a server without `Range` gets a 200 and the client restarts the file
from byte 0 (logged as `server ignored Range`). A temporary read stall retries
instead of stopping, so Wi-Fi retransmissions are transparent. A 404 or a
permanently bad file keeps retrying with the 1 s → 30 s backoff until
`/speaker/stop`.

### Local media server

[`tools/media_server.py`](tools/media_server.py) serves one flat directory of
WAV files to the device and to the browser file picker:

```bash
python3 tools/media_server.py --dir ~/audio --port 9000
```

* `GET /files` — JSON list with `name`, size, rate, channels, bits,
  `duration_s`, `playable` and `error`; CORS is enabled so the ESP web page can
  fetch it directly.
* `GET /<name>.wav` — `Content-Length`, `Accept-Ranges`, and single-range
  `Range` support (`206` with `Content-Range`, `416` for invalid ranges).
* `GET /` — a small human-readable index.

Set the base URL once (it must be the server root, where `/files` lives), then
play a file by name:

```bash
curl "http://<esp-ip>:8081/speaker/config?base=http://<pc-ip>:9000/"
curl "http://<esp-ip>:8081/speaker/play?src=http&name=F.wav"
curl "http://<esp-ip>:8081/speaker.json"
```

In the UI: **Звук → Динамик → Сервер**, press «Применить сервер», refresh the
file list, choose a file and play. The browser fetches `<base>files` directly
from the PC; the ESP does not proxy the list, so the media server must be
reachable from both the browser and the device. The base URL plus the
percent-encoded file name must fit in 127 characters; files are finite, the WAV
`data` size is the end marker, and offsets are read as 64-bit (the diagnostic
`http_bytes` counter is 32-bit, so it wraps only beyond 4 GiB). Files that are
not PCM 16 kHz mono s16 are listed but disabled; convert with:

```bash
ffmpeg -i input.wav -ar 16000 -ac 1 -c:a pcm_s16le output.wav
```

`python3 -m http.server` can serve a full URL and playback still stops at EOF,
but it has no `Range`, no `/files` and no CORS: a dropped connection restarts
from byte 0 and the UI list will not load. `tools/wav_server.py` remains the
endless 440 Hz HTTP tone used for stream tests.

The speaker card polls `/speaker.json` only while the «Звук» tab is visible:
every 500 ms when no speaker source is active and every 2 s while one is
active. Speaker buttons request an immediate refresh. `/speaker.json` reports
`state`, `source`, `vol`, `fill_ms`,
`under`/`over`/`skips`, `rtp_*`, `http_bytes`, `http_conn`, `http_resume`,
`net_err`, `url`, `base`, `group`, `port` and `rate`.

---

## HTTP endpoints

| Port | Path | Purpose |
| --- | --- | --- |
| 8080 | `/audio.wav` | live WAV (chunked, endless) |
| 8080 | `/` | one-line info |
| 8081 | `/` | control UI: IMU cube, servos, audio/STT, speaker, system + OTA |
| 8081 | `/status` | dense text status page, auto-refresh 2 s |
| 8081 | `/status.json` | machine-readable counters |
| 8081 | `POST /ota` | `?key=...`, raw `firmware.bin` body, writes the inactive slot |
| 8081 | `/ota.html` | minimal upload page (fallback for the UI tab) |
| 8081 | `/eye.json` | MPU6050 orientation, impact and calibration state |
| 8081 | `/servo` | `?id=0..2&a=0..180` set angle (0 = both) |
| 8081 | `/servo/limits` | `?id=..&lo=..&hi=..` set limits (persisted) |
| 8081 | `/servo/slew` | `?id=..&dps=0..1000` set slew (persisted) |
| 8081 | `/servo/home` | both servos to 90° |
| 8081 | `/servo.json` | angle, fractional `pos`, limits, slew, `duty` and PWM `freq` |
| 8081 | `/servo.html` | servo control page (sliders, limits, slew; kept as fallback) |
| 8081 | `/stream.sdp` | SDP matching the compiled RTP settings |
| 8081 | `/speaker.json` | speaker state/source/volume/fill, RTP/HTTP counters, url/base/group/port |
| 8081 | `/speaker/play` | `?src=rtp`, `?src=http&url=...`, or `?src=http&name=F.wav` |
| 8081 | `/speaker/stop` | stop the speaker source (tones still work) |
| 8081 | `/speaker/volume` | `?v=0..100`; applied immediately, saved to NVS after a 2 s debounce |
| 8081 | `/speaker/config` | `?base=..&url=..&group=..&port=..` (all optional, persisted) |
| 8081 | `/speaker/beep` | `?f=100..8000&ms=20..2000` test tone |
| 8081 | `/speaker.html` | fallback speaker page (volume, beep, base + file name, RTP settings) |
| 8081 | `/lcd.json` | display ready/mode/busy/image/error, brightness, rotation, IP/RSSI/state and storage bytes |
| 8081 | `/lcd/show` | `?name=face.png` decode a stored image and show it |
| 8081 | `/lcd/status` | show the live IP/RSSI/activity dashboard |
| 8081 | `/lcd/off` | blank the display (backlight stays at its setting) |
| 8081 | `/lcd/backlight` | `?v=0..100`; immediate, saved to NVS `lcd/bright` |
| 8081 | `/lcd/rotation` | `?r=0..3` (0/90/180/270°); saved to NVS `lcd/rot` |
| 8081 | `/images.json` | list stored PNG names/sizes and SPIFFS total/used/free bytes |
| 8081 | `POST /images/upload` | `?name=face.png`, raw PNG body (max 512 KiB, 240×240) |
| 8081 | `POST /images/delete` | `?name=face.png` remove a stored image |

The display and image endpoints are open on the LAN, like the servo/speaker
controls; they are not protected by `OTA_KEY`. Uploads are checked by the PNG
signature and IHDR dimensions before replacing a file. The browser UI
center-crops and scales the selected image to 240×240 before upload; an image
uploaded with curl must already be 240×240.

The status page shows IP, RSSI, uptime, rate, RTP/HTTP/I2S counters (including
I2S resyncs), peak level, free heap and the STT state / last transcript.
`/status.json` adds `stt_enabled`, `stt_state`, `stt_connected`,
`stt_server_down`, `stt_conn_fail`, `stt_utts`, `stt_bytes`, `stt_errors`,
`stt_no_speech`, `stt_text`, plus `peak` (max |s16| over the last 5 s window),
`slot` (running OTA partition label), `fw` (application version) and the speaker
counters `spk_ready`, `spk_state`, `spk_source`, `spk_vol`, `spk_under`,
`spk_over`, `spk_skips`, `spk_rtp_lost`, `spk_http_bytes`, `spk_http_conn` and
`spk_http_resume`. It stays responsive
while audio is streaming because the audio and control servers are separate.

## Web UI

`http://<ip>:8081/` is a single self-contained page served from flash; it has
five tabs and no external assets or CDN requests:

| Tab | What it does |
| --- | --- |
| Ориентация | 3D cube + eye preview, roll/pitch/yaw, `\|a\|`, gyro, impact flash. Polls `/eye.json` every 50 ms when the speaker is idle (2 s while a speaker source is active) |
| Сервоприводы | angle readout, limit-bounded sliders, ±1 steps, limits/slew form, joystick, home/centre. Polls `/servo.json` every 200 ms |
| Звук | play/stop the live `:8080/audio.wav`, level meter, RTP/SDP links, STT state and last transcript, plus the «Динамик» speaker card (volume, beep, RTP/HTTP source, media-server base and `.wav` file list) |
| Экран | display mode/image/activity/IP/RSSI, brightness and rotation controls, PNG upload (center-cropped in the browser to 240×240), stored-image list with Show/Delete. Polls `/lcd.json` every 1 s while visible |
| Система | IP/AP/RSSI/heap/uptime/slot/fw, counters, firmware upload with progress |

Notes:

- The IMU tab polls `/eye.json` at 20 Hz because ESP-IDF's HTTP server has no
  HTTP keep-alive: each sample is a short-lived TCP connection. The page
  smooths between samples (`nlerp` with a gyro-dependent time constant), pauses
  polling when the tab is hidden and backs off to 1 s on errors. When a speaker
  source is active, JSON polling is deliberately slowed (orientation/servo
  2 s, speaker 2 s, status 3 s) so control traffic cannot starve the audio
  stream; speaker buttons still refresh the speaker card immediately.
- «Обнулить» subtracts the current orientation **in the browser only**; it is
  not sent to the firmware and is lost on reload. «Оси / инверсия» is also
  display-only and kept in `localStorage`.
- Sliders and the joystick are clamped to the servo's `lo..hi`, because the
  firmware drives **both** servos to 90° on an out-of-limits angle. Limits and
  slew are persisted in NVS by the firmware.
- The audio tab opens the WAV stream only after «Слушать» and closes it on
  «Стоп», so the single HTTP audio client is free for VLC again.
- The «Динамик» card polls `/speaker.json` while the «Звук» tab is visible
  (500 ms idle, 2 s while a source is active) and refreshes immediately after a
  speaker button. The server base is stored in NVS by `/speaker/config`, and
  the file dropdown is fetched directly from `<base>files` (the provided media
  server sends CORS); the ESP plays the selection by name. Playback refuses a
  stale list that belongs to another base, so a removed file is not requested
  by accident. RTP plays without a server/file selection.
- The «Экран» tab lists `/images.json` when the tab opens. A file is decoded
  in the browser, center-cropped to a square, scaled to 240×240 and uploaded
  as PNG. The firmware stores it under `/img`; «Показать» calls `/lcd/show`,
  and images are not restored after a reboot (the status dashboard returns).
- The OTA tab posts the chosen `.bin` to `/ota?key=...`, shows upload progress,
  then waits up to 60 s for `/status.json` and reports the new `slot`. Polling
  is suspended during the upload so it cannot compete with the flash write.
- Open the page from the device (`http://<ip>:8081/`). Opening the HTML from
  disk does not work: the firmware's JSON endpoints send no CORS headers, so a
  `file://` page cannot read them (the page says so and stops polling).

The page source is [`src/web/index.html`](src/web/index.html). Before every
build, [`tools/pio_gen_web.py`](tools/pio_gen_web.py) — a PlatformIO
`extra_scripts` hook configured in [`platformio.ini`](platformio.ini) — runs
[`tools/gen_web_ui.py`](tools/gen_web_ui.py), which regenerates
`src/web_ui_html.c` only when the page actually changed. That file is a plain
byte array in `.rodata` (flash), served by [`src/web_ui.c`](src/web_ui.c) as
`GET /`. Regenerate by hand with:

```bash
python3 tools/gen_web_ui.py
```

ESP-IDF's own `EMBED_TXTFILES` is not used on purpose: PlatformIO's ESP-IDF
integration compiles the project's sources itself from the CMake code model
and cannot build the `.S` object that `EMBED_TXTFILES` generates (the build
fails on a missing `index.html.S`).

The HTTP stream is usable by one client at a time: there is a single fan-out
queue, so two simultaneous HTTP listeners split the 20 ms blocks and both sound
broken. The RTP multicast stream is independent and supports any number of
listeners.

---

## Motion sensor (MPU6050)

The `eye` task (core 0, prio 3, 5 ms) reads the MPU6050 over I²C, applies the
stored accelerometer calibration, runs a 6-axis Madgwick filter and detects
impacts. It is independent of the audio tasks.

On boot it resets the sensor, then averages 200 gyro samples (1 s) to measure
the zero-rate bias — **keep the device still for the first second**; the log
prints the bias and `stale` clears afterwards.

`/eye.json` fields:

| Field | Meaning |
| --- | --- |
| `sensor` | sensor answered and is configured |
| `stale` | fusion frozen (bad reads, gyro calibration, sensor lost) |
| `impact`, `impacts` | impact flag and total count (`\|a\| > 2 g`, 200 ms cooldown) |
| `q` | orientation quaternion `w x y z` |
| `roll`, `pitch`, `yaw` | degrees; yaw drifts slowly (no magnetometer) |
| `g` | calibrated `\|a\|` in g (≈1.00 at rest) |
| `gyro` | bias-corrected angular rate magnitude, °/s |
| `cal.mode`, `cal.progress` | calibration state machine |
| `bias` | accelerometer bias from NVS (g) |
| `i2c_err`, `bad` | I²C failures and consecutive bad reads |

The 5 s stats log gains `imu=ok|stale|missing` plus `i2c_err` and `impacts`.
If the sensor is unplugged the task marks it missing, freezes the fusion and
probes every 5 s; plugging it back re-runs the gyro calibration.

See [`EYE_PORT_PLAN.md`](EYE_PORT_PLAN.md) for the port notes and calibration
details.

## Servos (2× SG90)

The `actuator` task (core 0, prio 3, 5 ms) drains a static command queue,
integrates the slew and updates two LEDC channels. Both servos are driven to
90° at boot.

| Endpoint | Effect |
| --- | --- |
| `/servo?id=0..2&a=0..180` | set angle (0 = both, 1 = GPIO4, 2 = GPIO5) |
| `/servo/limits?id=..&lo=..&hi=..` | set limits, persisted in NVS |
| `/servo/slew?id=..&dps=0..1000` | slew rate, 0 = immediate, persisted |
| `/servo/home` | both to 90° |
| `/servo.json` | current angle, fractional pos, limits, slew, duty, freq |
| `/servo.html` | control page with sliders (the UI tab has a joystick too) |

An angle outside 0–180° or outside the servo's limits makes **both** servos go
to 90°, matching the reference sketch. Limits are clamped to
`0 ≤ lo ≤ hi ≤ 180`; slew above 1000 °/s is clamped. Commands go through a
depth-8 queue, so a full queue answers 503 instead of blocking the HTTP server.
The five-second stats line ends with `srv=<angle1>/<angle2>`.

Slew is integrated at 200 Hz and the LEDC duty is computed from the
**fractional** position, not the rounded angle: one 14-bit duty tick is 1.22 µs,
about 0.12°, so a slow slew moves in sub-degree steps instead of 1° jumps.
`/servo.json` reports the fractional `pos` and the raw `duty` read back from the
peripheral, which also makes the PWM path easy to verify.

## Firmware updates (OTA)

[`partitions.csv`](partitions.csv) has two 4 MB application slots (`ota_0` at
0x10000, `ota_1` at 0x410000) and an `otadata` partition, so an update is
written to the inactive slot and the bootloader switches to it on the next
reset.

**First time, over USB** — the previous layout had a single `factory` slot, so
OTA cannot bootstrap itself:

```bash
pio run -t upload        # bootloader, new partition table, ota_data_initial, ota_0
tools/flash_model.sh /dev/ttyUSB0 model/hey_jarvis.tflite   # model moved to 0x810000
```

The first flash changes the NVS partition size and rewrites `otadata`, so the
accelerometer/servo calibration stored in NVS may reset; the wake-word model
must be re-flashed because its partition moved.

**After that, over the network:**

```bash
pio run --disable-auto-clean
curl -X POST --data-binary @.pio/build/esp32-s3-n16r8/firmware.bin \
     "http://<ip>:8081/ota?key=esp32-mic-ota"
```

or open `http://<ip>:8081/ota.html`, enter the key and pick the `.bin`. The
handler streams the body into the inactive slot, validates it with
`esp_ota_end()`, selects it with `esp_ota_set_boot_partition()` and reboots.
Log:

```
ota: writing 'ota_1' at 0x00410000 (4096 KiB)
ota: 512 KiB written
ota: 1152 KiB uploaded, rebooting into 'ota_1'
...
app: running from 'ota_1' at 0x00410000
```

The key is `OTA_KEY` in [`include/secrets.h`](include/secrets.h); an empty key
disables the endpoint, a wrong key answers 403 and logs `rejected: bad key`.
There is no TLS on this link, so keep it to a trusted LAN or the fallback AP.

Rollback is not enabled yet. Enabling it takes
`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y` in `sdkconfig.defaults` plus a USB
re-flash of the bootloader; the `esp_ota_mark_app_valid_cancel_rollback()` hook
is already in `app_main`, guarded by that option, so an image that crashes
before startup completes would be rolled back on the next reset.

---

## CPU usage per task

[`src/cpu_stats.c`](src/cpu_stats.c) prints a per-task table every 10 s from the
FreeRTOS run-time counters (`CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS` with the
ESP timer, microsecond resolution). Percentages are relative to **all** CPU
time — both cores — so a task that owns one core reads 50.0 %:

```
I (120000) cpu: 10000 ms window, busy 34.2% of 2 cores
I (120000) cpu:   29.4%  wake         p6   stack 6872 B
I (120000) cpu:    2.1%  mic          p10  stack 1024 B
I (120000) cpu:   32.9%  IDLE1        p0   stack 1100 B
```

Values are deltas over the last window, not since boot. Tasks are matched
between snapshots by handle **and** name — `httpd` appears twice because the
audio (8080) and control (8081) servers are separate tasks with the same name.
Interrupt time is charged to the task that was interrupted, so ISR cost shows
up inside the running task rather than on its own line. A task whose counter
went backwards (deleted and re-created, or the 32-bit counter wrapped) is
reported as 0 instead of a bogus multi-thousand-percent outlier.

For a release build set `CPU_STATS_ENABLE 0` in
[`include/app_config.h`](include/app_config.h) (or add
`-DCPU_STATS_ENABLE=0` to `build_flags`): the reporter task, the table and the
`uxTaskGetSystemState` call are compiled out. To drop the per-context-switch
counter as well, set `CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS=n` in
[`sdkconfig.defaults`](sdkconfig.defaults) and do a clean build.

---

## How it works

```
 I2S DMA (6 x 10 ms)
        │ i2s_channel_read(), 20 ms blocks
        ▼
 mic_task (core 1, prio 10)         24-bit left slot -> s16, RTP timestamp
        │ static FreeRTOS queues (audio_block_t, 648 B)
        ├──────────────► rtp_task  (core 0, prio 6)  -> RTP/UDP multicast
        └──────────────► http audio handler (httpd task, :8080)
```

* I2S: Philips standard, 32-bit slot, 32-bit data width, stereo slots. The
  INMP441 needs 32 SCK per word; with `L/R` grounded only the left slot carries
  valid data. The 24-bit sample is left-justified, so `pcm = raw >> 16`.
* 6 DMA buffers × 10 ms = 60 ms of hardware slack, plus a 320 ms RTP queue;
  Wi-Fi jitter does not stop the I2S DMA.
* RTP header is built byte-by-byte (V=2, PT=11, marker on the first packet
  after a reconnect, big-endian sequence/timestamp, SSRC from the MAC).
  Timestamp advances by one per sample, so dropped blocks appear as real gaps.
* Wi-Fi power save is disabled (`WIFI_PS_NONE`) for stable latency; reconnect
  uses exponential backoff (1 s → 30 s).
* No heap allocation in capture/send paths. All working buffers and queues are
  static; the task stacks are 3–6 KB because the large buffers are static.

The speaker output is a separate path:

```
RTP/UDP L16  or  HTTP WAV (media_server.py)
          │
          ▼
      spk_net task ──► spk_ring (1 s, SPSC) ──► speaker task ──► I2S1 TX (MAX98357A)
```

The amplifier task owns `I2S_NUM_1`; the microphone keeps I2S0. The network
task receives RTP or finite HTTP files and pushes 320-sample PCM chunks into the
lock-free ring. The speaker task drains it in 20 ms chunks, applies the volume
ramp and handles queued boot/wake/beep tones. Volume is written to NVS after a
2 s quiet period; URL/base/RTP config changes are persisted only when they
actually change.

The display is another independent path:

```
 /img/<name>.png ──► pngle decoder ──► PSRAM framebuffer (115,200 B)
                                                │
 status dashboard (IP/RSSI/state, 1 Hz) ────────┤
                                                ▼
                                       SPI2 DMA ──► GC9A01
```

The low-priority `lcd` task (core 0, priority 2) owns the panel and the
framebuffer. In status mode it repaints the dashboard once per second; showing
a PNG decodes the file into the same framebuffer and then flushes the full
frame (about 23 ms at 40 MHz). All SPIFFS access is serialized with a mutex,
because the upload/list/delete HTTP handlers use the same filesystem while the
display task reads an image. The PNG decoder's per-image buffers come from a
fixed 12 KiB PSRAM arena, and the framebuffer, PNG read buffer, upload buffer
and decoder object are all allocated once in PSRAM during init. There are no
heap allocations while decoding or flushing a frame.

### RTP packet layout

```
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|V=2|P|X|  CC   |M|     PT=11    |       sequence number         |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                           timestamp                           |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                             SSRC                              |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|               320 x int16 big-endian PCM (640 B)              |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

Wire cost: ~272 kbit/s at IP level and ~287 kbit/s on Ethernet at 16 kHz
(652 B RTP packet every 20 ms). The static assert in `rtp_stream.c` keeps the
packet below one Ethernet MTU if the sample rate/frame size is changed.

---

## Troubleshooting

| Symptom | Things to check |
| --- | --- |
| No serial output | Use the **UART** USB port, 115200 baud; GPIO20 is mic data, native USB is unavailable |
| Wi-Fi never connects | 2.4 GHz AP only (S3 has no 5 GHz); SSID/password; `secrets.h` still `CHANGE_ME`; RSSI in the status page |
| VLC says "nothing to play" for the SDP | Use `--demux=avformat` (see `tools/play_vlc.sh`) or use the HTTP WAV URL |
| VLC plays too fast / too slow | The receiver assumed the wrong rate (plain `rtp://` assumes 44.1 kHz); use the SDP or HTTP WAV |
| No RTP audio | Firewall must allow UDP 5004; some APs block multicast — switch `STREAM_DEST_IP` to the PC IP (unicast) or use HTTP WAV |
| No HTTP audio | Firewall must allow TCP 8080; status page on 8081 confirms the device is alive |
| Audio very quiet | Raise `MIC_GAIN` (try 16 = +24 dB), check the VLC/PC volume, and look at the `peak` value in the 5 s stats log; a quiet room is around −30 dBFS (a few hundred LSB after 16-bit conversion) |
| Clipped/distorted | Lower `MIC_GAIN`; keep the stats `peak` below ~32000. Move the mic away from the source; INMP441 is −26 dBFS at 94 dB SPL |
| `first block: raw[0]=-1` | Normal. The INMP441 drives 24 bits and the following 8 bits float (often read as `0xFF`); `MIC_RAW_SHIFT` discards them, so this does not affect audio |
| Left/right slot peaks differ a lot | The boot log prints both. If `right` is much larger than `left`, tie L/R to 3V3 and set `MIC_SLOT_INDEX 1` (or tie L/R to GND for the default left slot) |
| `dma_ovf` or `resync` counter grows | Wi-Fi/flash stalls longer than the 60 ms DMA buffer; move closer to the AP or reduce competing traffic |
| HTTP stream latency ~0.5–1 s | Expected for TCP/WAV; use RTP for lower latency |
| No sound from the speaker | `curl http://<ip>:8081/speaker.json` and `/speaker/beep`; check volume, MAX98357A power and BCLK/LRC/DIN 18/21/47, and `SPK_ENABLE`; check `state`/`source` and the serial log |
| Speaker crackles at high volume | Use a stiffer, separate 5 V feed with a bulk capacitor and short leads; a weak rail was verified to cause crackling. If both a WAV and `/speaker/beep` crackle, suspect the supply |
| Speaker file list is empty / list error | Run `tools/media_server.py`, use its root as the base URL (`http://<pc-ip>:9000/`), allow TCP 9000, and make sure the browser can reach the PC (CORS is provided by the server) |
| A file restarts from the beginning after a connection drop | The server ignored `Range` (e.g. `python3 -m http.server`); `http_resume` stays 0. Use `tools/media_server.py` for byte-accurate resume |
| A WAV is rejected or disabled in the list | It must be PCM 16 kHz mono 16-bit with a finite data chunk; convert with ffmpeg. `GET /files` reports the detected format |
| Speaker source retries forever and never stops | A missing/404 or permanently corrupt file is not EOF; it retries with backoff until `/speaker/stop`. A valid finite file stops at EOF. Check the URL/name and `net_err` |
| Audio on the speaker becomes choppy after a wake when the ASR server is down | The STT client now tries at most 5 short connects per utterance and then pauses for 60 s (`stt_server_down`); wake events during the pause are ignored. Check `stt_conn_fail` and make sure `STT_WS_HOST` is reachable. If the server is healthy and glitches remain, close extra UI clients and test with slower polling / a larger HTTP buffer |
| No incoming RTP in the speaker | `play?src=rtp`; UDP 5004 open; sender must use 16 kHz mono L16 with payload type 11; check `rtp_lost`/`rtp_pkts` |
| Display stays black | Check 3.3 V/GND, BLK on GPIO15 and the boot log (`lcd:` lines); verify `/lcd.json` reports `ready:true`, and that brightness (`/lcd/backlight?v=100`) is not 0 |
| Display colours swapped or inverted | Change `LCD_MADCTL_BGR` / `LCD_INVERT_COLORS` in `include/lcd_config.h` |
| Display text is mirrored | Change the four `LCD_MADCTL_ROT0..3` values in `include/lcd_config.h`; the defaults follow the Adafruit GC9A01A convention |
| `/images*` answers 503 | The `images` partition is missing; flash the updated partition table over USB (`pio run -t upload`) once |
| Upload is rejected | The browser crops to 240×240 automatically; for curl uploads the PNG must already be 240×240, valid PNG, and at most 512 KiB |
| Image show fails | Check `/lcd.json` `error` and the serial log; confirm the file is listed by `/images.json`; 16-bit/interlaced PNGs are supported by pngle, but the canvas is still 240×240 |
| Display DMA/PSRAM corruption | Set `LCD_PSRAM_DMA_DIRECT 0` in `include/lcd_config.h` to use internal bounce buffers |
| Build cannot write `~/.platformio` | Set `PLATFORMIO_CORE_DIR` to a writable core directory (see Build section) |

---

## Files

```
platformio.ini            board / flash / framework settings
sdkconfig.defaults        console on UART0, 16 MB flash, 1 kHz tick
include/
  app_config.h            pins, audio format, RTP/HTTP settings, task sizes
  secrets.h               Wi-Fi network list + fallback AP (git-ignored)
  wifi_cred.h             one {ssid, password} entry
  secrets.h.example       template
  audio_block.h           fixed 20 ms PCM block + RTP timestamp
  app_stats.h             cross-task counters
  stream_hub.h            static fan-out queues
  eye_config.h            MPU6050 I2C pins, 200 Hz task, fusion/impact/cal constants
  eye.h                   eye task API and status snapshot
  mpu6050.h               register-level IMU driver
  eye_http.h              /eye.json handler
  servo_config.h          servo pins, pulse range, LEDC channels, limits
  servo.h                 servo state and command types
  actuator.h              actuator task API and command queue
  servo_http.h            /servo* handlers and the control page
  speaker_config.h        MAX98357A pins, ring/tone/volume/network settings
  speaker.h               I2S TX, tones, stream API, volume
  speaker_http.h          /speaker* handlers and fallback page
  spk_ring.h              lock-free SPSC jitter ring API
  spk_net.h               RTP/HTTP source task + NVS config API
  cpu_stats.h             CPU usage reporter API
  ota_http.h              OTA upload endpoint
  web_ui.h                GET / handler for the embedded control page
  lcd_config.h            GC9A01 pins, SPI/PSRAM, backlight, image-store limits
  lcd.h                   display task API, mode and status snapshot
  lcd_images.h            SPIFFS image-store mount/lock/name helpers
  lcd_http.h              /lcd* and /images* endpoint registration
  wifi_sta.h / mic_i2s.h / rtp_stream.h / http_stream.h
src/
  main.c                  init order + 5 s stats log
  stream_hub.c            static queue creation and push
  wifi_sta.c              multi-network STA, fallback AP, scan + rejoin
  mic_i2s.c               I2S init, 24->16 conversion, capture task
  rtp_stream.c            RTP packetizer and UDP multicast sender
  http_stream.c           live WAV stream, status page, SDP
  speaker.c               I2S1 TX, tones, ring consumer, volume, NVS debounce
  spk_ring.c              lock-free PCM ring
  spk_net.c               RTP receiver + finite-file HTTP WAV client with Range
  speaker_http.c          /speaker* endpoints + /speaker.html fallback
  eye.c                   IMU task: calibration, Madgwick fusion, impact detection
  mpu6050.c               I²C bus/device setup, burst read, sensor recovery
  eye_http.c              /eye.json
  servo.c                 LEDC PWM, angle map, limits/slew, NVS persistence
  actuator.c              actuator task: command queue, slew, snapshot
  servo_http.c            /servo*, /servo.json, /servo.html
  ota_http.c              POST /ota firmware upload + /ota.html
  cpu_stats.c             per-task CPU usage table (FreeRTOS run-time stats)
  lcd.c                   GC9A01 driver, PSRAM framebuffer, status dashboard, PNG decode
  lcd_images.c            images SPIFFS mount, mutex, name validation, delete/exists
  lcd_http.c              /lcd* and /images* handlers (list, upload, delete)
  lcd_font.h              8x8 public-domain bitmap font for the dashboard
  pngle.c / pngle.h       vendored MIT PNG decoder (static working pool)
  web_ui.c                serves the embedded page as GET /
  web_ui_html.c           generated byte array of src/web/index.html (do not edit)
  web/index.html          single-page control UI: HTML + CSS + JS, edited here
  stt_wake.cpp            microfrontend + TFLite wake-word runner (Phase 0)
  stt_ws.c                WebSocket client stub (disabled until host set)
tools/
  stream.sdp              receiver description (multicast defaults)
  play_vlc.sh             VLC with the required demux flag
  play_http.sh            VLC HTTP WAV URL
  record.sh               ffmpeg WAV recorder
  rtp_record.py           pure-Python RTP L16 -> WAV recorder
  rtp_send_test.py        synthetic tone sender for receiver tests
  media_server.py         multi-file WAV server: /files JSON, CORS, Range resume
  wav_server.py           endless 440 Hz HTTP WAV test source
  test_spk_ring.c         host-side test for the speaker jitter ring
  gen_web_ui.py           src/web/index.html -> src/web_ui_html.c
  pio_gen_web.py          PlatformIO pre-build hook that runs the generator
third_party/pngle/LICENSE  pngle licence
README.ru.md              short Russian guide: pins, files, build, usage
model/hey_jarvis.tflite   pre-trained microWakeWord v2 bring-up model
```

---

## Verification status

* Firmware builds cleanly with ESP-IDF 6.1 / PlatformIO 8.0.0 and
  `-Wall -Wextra` produced **no project warnings**. Current size with the STT
  stack, eye (MPU6050), servos, speaker stack, GC9A01 display and embedded web
  UI: **141,888 B RAM (43.3 %)** and **1,361,499 B flash (32.5 % of the 4 MB
  app partition)**; the embedded page is 79,847 bytes in flash, not RAM.
* Host-side checks: `tools/test_spk_ring.c` passes in normal and sanitizer
  builds; `tools/media_server.py` was verified with curl for `/files` JSON/CORS,
  full download, Range 206 + `Content-Range`, and 416; generated page and
  `/speaker.html` JavaScript pass `node --check`; the new «Экран» JavaScript
  passes `node --check`; the `SPK_ENABLE=0` syntax check passes for the
  speaker modules. The vendored pngle decoder decoded a generated 240×240
  RGBA PNG on the host (57,600 pixel callbacks) with its static working pool.
* Host-side receiver path verified with a synthetic RTP stream:
  `ffmpeg` + SDP → 16 kHz mono WAV, VLC + SDP (via `--demux=avformat`) decodes
  16 kHz mono, and `tools/rtp_record.py` produces a correct 3 s WAV.
* Board testing confirmed the speaker output path (RTP and HTTP WAV) and the
  outbound RTP path. The finite-file stop, HTTP Range resume, the server
  file-list flow, the ASR circuit breaker and the adaptive UI poll intervals
  still need the Phase 5b/5c checklists in
  [`SPEAKER_PLAN.md`](SPEAKER_PLAN.md); mic alignment and real Wi-Fi loss are
  also best checked on the board.
* The GC9A01 path has been compiled and its decoder tested on the host, but
  the panel, PSRAM direct DMA, backlight PWM, browser upload/delete flow and
  status dashboard still need on-board verification. Flash the new partition
  table over USB once before testing `/images*`.


---

## Speech recognition (Phase 1)

The wake-word/transcribe-server work is described in [STT_PLAN.md](STT_PLAN.md).
Phase 1 is implemented:

* `src/stt_wake.cpp` runs the microWakeWord frontend and the **v2 `hey_jarvis`**
  model (52 KB, `[1,3,40]` input -> inference every 30 ms).
* `src/stt_ws.c` is a **live stream**, not a recording: every 20 ms block goes
  into a 10 s PSRAM ring (320,000 B), and the upload task drains it as the
  socket frees up. When the wake fires, the first frame above the VAD
  threshold opens the session (after a 200 ms guard so the wake word's own
  tail does not trigger it), with 300 ms of pre-roll taken from the ring:
  `{"type":"start",...}` -> binary PCM16LE mono 16 kHz frames as they arrive ->
  `{"type":"stop"}` on 1.5 s of trailing silence (30 s session cap).
  If the reader falls a whole ring behind, new blocks are dropped; after
  200 ms of cumulative drops the utterance is aborted. Memory does not grow
  with utterance length, so 30 s costs the same 320 KB.
* The final transcript is printed on the serial console
  (`stt_ws: final: "..."`) and shown on the status page and `/status.json`.
  RTP/HTTP streaming is untouched and keeps working during uploads.

Configure the server in [`include/stt_config.h`](include/stt_config.h):

| Setting | Default | Meaning |
| --- | --- | --- |
| `STT_WS_HOST` | `192.168.1.107` | transcribe-server LAN IP; **empty disables uploads** |
| `STT_WS_PORT` | 8010 | HTTP/WebSocket port |
| `STT_WS_PATH` | `/v1/audio/stream` | streaming endpoint |
| `STT_WS_TOKEN` | `""` | `Authorization: Bearer ...` when the server uses `--api-key` |
| `STT_WS_MODEL` | `""` | model alias, empty = server default |
| `STT_WS_LANGUAGE` | `""` | language hint; empty = server default |
| `STT_WS_PNC` / `STT_WS_ITN` | 1 / 1 | punctuation / inverse text normalisation |
| `STT_VAD_PEAK_MIN` | 1800 | speech threshold on the post-gain peak |
| `STT_END_SILENCE_MS` | 1500 | trailing silence that ends an utterance |
| `STT_MAX_UTTERANCE_MS` | 30000 | session cap; no extra RAM when raised |
| `STT_RING_MS` | 10000 | PSRAM stream buffer (pre-roll + network backlog) |
| `STT_STREAM_DROP_LIMIT_MS` | 200 | abort after this much dropped audio |
| `STT_WS_CONNECT_TIMEOUT_MS` | 2000 | per-attempt connect/network timeout |
| `STT_WS_CONNECT_MAX_ATTEMPTS` | 5 | failed connects per utterance before the breaker trips |
| `STT_WS_CONNECT_RETRY_MS` | 500 | delay between those attempts |
| `STT_WS_SERVER_COOLDOWN_MS` | 60000 | STT network pause after the breaker trips |

The server must listen on the LAN (`--host 0.0.0.0`; it binds `127.0.0.1` by
default) and run a real engine (`--engine transcribe -m <model>`), otherwise
it answers with the fake engine. It accepts plain `ws://` on port 8010 and
closes the connection after each `final`. The client owns the WebSocket
lifecycle (auto/close reconnect is disabled): each utterance gets up to 5
connect attempts, then the source is stopped and wakes are ignored for 60 s.
After the cooldown the next wake gets one probe; a successful connect resets
the breaker. This keeps an unreachable ASR server from generating an endless
connection storm while the speaker is streaming. `/status.json` reports
`stt_server_down` and `stt_conn_fail`.

Tune the VAD from the 5 s stats line: while the room is quiet, note `peak` and
set `STT_VAD_PEAK_MIN` to roughly 3x that idle value. The log prints the
utterance and speech durations, and the status page shows the capture state,
uploaded bytes, errors and the last transcript.

Flash the bring-up model after the firmware:

```bash
tools/flash_model.sh /dev/ttyUSB0 model/hey_jarvis.tflite
```

`esptool` is bundled with PlatformIO but is **not on `PATH`** by default. The
script searches `PATH`, `~/.platformio/packages/tool-esptool/esptool`, and
finally `pio pkg exec`. If you call it manually, use one of:

```bash
~/.platformio/packages/tool-esptool/esptool --chip esp32s3 \
    -p /dev/ttyUSB0 -b 460800 write_flash \
    0x810000 model/hey_jarvis.tflite

pio pkg exec -p tool-esptool -- esptool --chip esp32s3 \
    -p /dev/ttyUSB0 -b 460800 write_flash \
    0x810000 model/hey_jarvis.tflite
```

The offset `0x810000` comes from the `model` line in `partitions.csv`
(it moved there when the second OTA slot was added). Use the
UART port (`/dev/ttyUSB0`) for the console; the build keeps UART0 and disables
the USB-Serial-JTAG console.

Until a custom model is trained, the device looks for "Hey Jarvis". The custom
phrase is trained separately with microWakeWord on Colab; the firmware only
needs the resulting `.tflite` at the same partition offset.

> First build note: the managed components are downloaded and TFLite compiles
> thousands of objects. On a slow PC this is a long one-time build; incremental
> builds after that are much shorter. In this sandbox, set
> `IDF_COMPONENT_CACHE_PATH=$PWD/.pio-core/component-cache` in addition to
> `PLATFORMIO_CORE_DIR`.
