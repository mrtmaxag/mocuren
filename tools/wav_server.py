#!/usr/bin/env python3
"""Serve an endless 16 kHz mono s16le 440 Hz WAV over HTTP for the ESP32
speaker HTTP client.

    python3 tools/wav_server.py --port 9000
    curl "http://<esp-ip>:8081/speaker/play?src=http&url=http://<pc-ip>:9000/tone.wav"

The response advertises a very large Content-Length: the ESP-IDF HTTP client
treats a response without Content-Length (and without chunked encoding) as
chunked, so a close-delimited WAV body would not be parseable. Streaming stops
when the client disconnects.
"""

import argparse
import math
import struct
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

# 2 GiB: far more than any test needs, but a known length for the client.
HTTP_CONTENT_LENGTH = 0x7FFFFFFF
WAV_DATA_SIZE = 0xFFFFFFFF


def wav_header(rate: int, channels: int, bits: int) -> bytes:
    byte_rate = rate * channels * bits // 8
    block_align = channels * bits // 8
    return (
        b"RIFF"
        + struct.pack("<I", WAV_DATA_SIZE)
        + b"WAVE"
        + b"fmt "
        + struct.pack("<IHHIIHH", 16, 1, channels, rate, byte_rate,
                      block_align, bits)
        + b"data"
        + struct.pack("<I", WAV_DATA_SIZE)
    )


class WavServer(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True
    wav_path = "/tone.wav"
    rate = 16000
    freq = 440.0
    amp = 8000


class WavHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_GET(self) -> None:
        path = self.path.split("?", 1)[0]
        if path != self.server.wav_path:
            self.send_error(404, "not found")
            return

        rate = self.server.rate
        freq = self.server.freq
        amp = self.server.amp
        self.send_response(200)
        self.send_header("Content-Type", "audio/wav")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(HTTP_CONTENT_LENGTH))
        self.end_headers()

        try:
            self.wfile.write(wav_header(rate, 1, 16))
            phase = 0.0
            step = 2.0 * math.pi * freq / rate
            chunk_samples = rate // 10  # 100 ms
            while True:
                frames = bytearray()
                for _ in range(chunk_samples):
                    frames += struct.pack(
                        "<h", int(amp * math.sin(phase))
                    )
                    phase += step
                    if phase >= 2.0 * math.pi:
                        phase -= 2.0 * math.pi
                self.wfile.write(frames)
                self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError):
            pass

    def log_message(self, fmt: str, *args) -> None:
        # Keep one line per connection, not one per write.
        print(f"{self.address_string()} {fmt % args}", flush=True)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="0.0.0.0",
                        help="bind address (default: %(default)s)")
    parser.add_argument("--port", type=int, default=9000,
                        help="HTTP port (default: %(default)s)")
    parser.add_argument("--path", default="/tone.wav",
                        help="URL path to serve (default: %(default)s)")
    parser.add_argument("--freq", type=float, default=440.0,
                        help="tone frequency in Hz (default: %(default)s)")
    parser.add_argument("--rate", type=int, default=16000,
                        help="sample rate; must be 16000 (default: %(default)s)")
    parser.add_argument("--amp", type=int, default=8000,
                        help="peak amplitude, 0..32767 (default: %(default)s)")
    args = parser.parse_args()

    if args.rate != 16000:
        parser.error("the speaker expects 16 kHz mono PCM")
    if not 0 <= args.amp <= 32767:
        parser.error("--amp must be 0..32767")
    if not args.path.startswith("/"):
        parser.error("--path must start with /")

    server = WavServer((args.host, args.port), WavHandler)
    server.wav_path = args.path
    server.rate = args.rate
    server.freq = args.freq
    server.amp = args.amp

    print(f"serving endless {args.rate} Hz mono s16 WAV at "
          f"http://{args.host}:{args.port}{args.path}", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
