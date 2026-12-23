#!/usr/bin/env bash
# Record the RTP stream to a WAV file with ffmpeg.
# usage: tools/record.sh [output.wav] [seconds] [stream.sdp]
set -euo pipefail

HERE=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
OUT=${1:-"$HERE/capture.wav"}
SECONDS_TO_RECORD=${2:-30}
SDP=${3:-"$HERE/stream.sdp"}

exec ffmpeg -hide_banner -loglevel warning \
    -protocol_whitelist file,udp,rtp \
    -i "$SDP" \
    -t "$SECONDS_TO_RECORD" \
    -ac 1 -ar 16000 -c:a pcm_s16le -y "$OUT"
