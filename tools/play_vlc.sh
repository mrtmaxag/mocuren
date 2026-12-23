#!/usr/bin/env bash
# Play the RTP multicast stream in VLC.
#
# VLC 3.0.x mis-detects standalone SDP files with its default demuxer, so we
# force avformat (ffmpeg's SDP/L16 parser). HTTP WAV is the alternative that
# needs no flags: tools/play_http.sh <esp32-ip>
set -euo pipefail

HERE=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
SDP=${1:-"$HERE/stream.sdp"}

exec "${VLC_BIN:-vlc}" --demux=avformat --network-caching=200 "$SDP"
