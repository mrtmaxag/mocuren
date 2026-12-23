#!/usr/bin/env bash
# Play the zero-config HTTP WAV stream (works in the VLC GUI too).
set -euo pipefail

IP=${1:?usage: tools/play_http.sh <esp32-ip> [vlc]}

exec "${VLC_BIN:-vlc}" --network-caching=200 \
    "http://${IP}:8080/audio.wav"
