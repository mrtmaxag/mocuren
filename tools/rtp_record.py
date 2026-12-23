#!/usr/bin/env python3
"""Record an RTP L16 (16-bit linear PCM) stream to a WAV file.

Default receiver settings match the firmware defaults:
  multicast 239.255.42.99:5004, 16000 Hz, mono, PT 11.

Examples:
  python3 tools/rtp_record.py --seconds 10 --output capture.wav
  python3 tools/rtp_record.py --unicast --port 5004 --seconds 5 --output test.wav
"""

import argparse
import array
import socket
import struct
import sys
import time
import wave


RTP_HEADER_MIN = 12
PAYLOAD_L16_MONO = 11


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--group", default="239.255.42.99",
                        help="multicast group (default: %(default)s)")
    parser.add_argument("--port", type=int, default=5004,
                        help="UDP port (default: %(default)s)")
    parser.add_argument("--rate", type=int, default=16000,
                        help="sample rate in Hz (default: %(default)s)")
    parser.add_argument("--seconds", type=float, default=10.0,
                        help="record duration, 0 = until Ctrl-C (default: %(default)s)")
    parser.add_argument("--output", default="capture.wav",
                        help="output WAV file (default: %(default)s)")
    parser.add_argument("--unicast", action="store_true",
                        help="bind for unicast instead of joining a multicast group")
    args = parser.parse_args()

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(("", args.port))

    if not args.unicast:
        mreq = struct.pack("4s4s", socket.inet_aton(args.group),
                           socket.inet_aton("0.0.0.0"))
        sock.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, mreq)

    sock.settimeout(0.5)

    wav = wave.open(args.output, "wb")
    wav.setnchannels(1)
    wav.setsampwidth(2)
    wav.setframerate(args.rate)

    deadline = (time.monotonic() + args.seconds) if args.seconds > 0 else None
    packets = 0
    samples = 0
    silence = 0
    last_ts = None
    last_samples = 0
    started = time.monotonic()

    try:
        while deadline is None or time.monotonic() < deadline:
            try:
                data, _addr = sock.recvfrom(4096)
            except socket.timeout:
                continue

            if len(data) < RTP_HEADER_MIN:
                continue

            b0, b1, _seq, ts, _ssrc = struct.unpack(">BBHII", data[:RTP_HEADER_MIN])
            if (b0 >> 6) != 2:
                continue
            if (b1 & 0x7F) != PAYLOAD_L16_MONO:
                continue

            offset = RTP_HEADER_MIN + 4 * (b0 & 0x0F)
            if b0 & 0x10:  # header extension
                if len(data) < offset + 4:
                    continue
                ext_words = struct.unpack(">H", data[offset + 2:offset + 4])[0]
                offset += 4 + 4 * ext_words

            if offset > len(data):
                continue

            payload = data[offset:]
            if b0 & 0x20:  # padding
                pad = data[-1]
                if pad > len(payload):
                    continue
                payload = payload[:-pad]
            if len(payload) % 2:
                payload = payload[:-1]
            if not payload:
                continue

            # Insert silence for lost packets instead of compressing time.
            if last_ts is not None:
                expected = (last_ts + last_samples) & 0xFFFFFFFF
                gap = (ts - expected) & 0xFFFFFFFF
                if 0 < gap <= args.rate * 2:
                    wav.writeframes(b"\x00\x00" * gap)
                    silence += gap

            pcm = array.array("h")
            pcm.frombytes(payload)
            if sys.byteorder == "little":
                pcm.byteswap()  # RTP L16 is big-endian, WAV is little-endian

            wav.writeframes(pcm.tobytes())
            last_ts = ts
            last_samples = len(payload) // 2
            packets += 1
            samples += last_samples
    except KeyboardInterrupt:
        pass
    finally:
        wav.close()
        sock.close()

    elapsed = time.monotonic() - started
    print(f"{args.output}: {packets} packets, {samples} samples "
          f"({samples / args.rate:.2f} s of audio, {elapsed:.2f} s elapsed), "
          f"{silence} silence samples inserted")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
