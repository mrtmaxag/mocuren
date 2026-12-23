#!/usr/bin/env bash
# Flash a raw microWakeWord TFLite model into the `model` partition.
#
# usage: tools/flash_model.sh [serial-port] [model-file]
#
# The port can also be set with ESPPORT, the model with MODEL_FILE, and the
# partition offset with MODEL_OFFSET (default 0x810000, see partitions.csv).
set -euo pipefail

HERE=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
PORT=${1:-${ESPPORT:-}}
MODEL=${2:-${MODEL_FILE:-"$HERE/../model/hey_jarvis.tflite"}}
OFFSET=${MODEL_OFFSET:-0x810000}

if [ ! -f "$MODEL" ]; then
    echo "model file not found: $MODEL" >&2
    exit 2
fi

if [ -z "$PORT" ]; then
    for candidate in /dev/ttyUSB0 /dev/ttyACM0; do
        if [ -e "$candidate" ]; then
            PORT=$candidate
            break
        fi
    done
fi
if [ -z "$PORT" ]; then
    echo "usage: $0 [serial-port] [model-file]" >&2
    echo "no serial port detected; pass one explicitly, e.g. $0 /dev/ttyUSB0" >&2
    exit 2
fi

find_esptool() {
    if [ -n "${ESPTOOL_BIN:-}" ]; then
        if [ -x "$ESPTOOL_BIN" ]; then
            printf '%s\n' "$ESPTOOL_BIN"
            return 0
        fi
        return 1
    fi
    for candidate in esptool esptool.py; do
        if command -v "$candidate" >/dev/null 2>&1; then
            command -v "$candidate"
            return 0
        fi
    done
    for candidate in \
        "$HOME/.platformio/packages/tool-esptool/esptool" \
        "$HOME/.platformio/packages/tool-esptoolpy/esptool.py"; do
        if [ -x "$candidate" ]; then
            printf '%s\n' "$candidate"
            return 0
        fi
    done
    return 1
}

if ESPTOOL=$(find_esptool); then
    exec "$ESPTOOL" --chip esp32s3 -p "$PORT" -b 460800 \
        write_flash "$OFFSET" "$MODEL"
fi

# Last resort: PlatformIO's package runner (works even when the tool directory
# is not on PATH).
PIO_BIN=${PIO_BIN:-"$HOME/.platformio/penv/bin/pio"}
if [ -x "$PIO_BIN" ]; then
    exec "$PIO_BIN" pkg exec -p tool-esptool -- esptool \
        --chip esp32s3 -p "$PORT" -b 460800 write_flash "$OFFSET" "$MODEL"
fi

echo "esptool not found. Install it, set ESPTOOL_BIN, or install PlatformIO." >&2
echo "You can also run: pio pkg exec -p tool-esptool -- esptool ..." >&2
exit 1
