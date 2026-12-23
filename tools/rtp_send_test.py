#!/usr/bin/env python3
"""Send a synthetic 440 Hz RTP L16 stream to exercise the receiver side
without an ESP32.

Examples:
  # local unicast, and an SDP that matches it
  python3 tools/rtp_send_test.py --dest 127.0.0.1 --seconds 5 --sdp /tmp/test.sdp
  # multicast like the firmware defaults
  python3 tools/rtp_send_test.py --seconds 10
"""

import argparse
import math
import socket
import struct
import time


def write_sdp(path: str, dest: str, port: int, rate: int) -> None:
    with open(path, "w", encoding="ascii") as f:
        f.write(
            "v=0\n"
            f"o=- 0 0 IN IP4 {dest}\n"
            "s=ESP32 INMP441 test tone\n"
            f"c=IN IP4 {dest}\n"
            "t=0 0\n"
            f"m=audio {port} RTP/AVP 11\n"
            f"a=rtpmap:11 L16/{rate}/1\n"
            "a=ptime:20\n"
        )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dest", default="239.255.42.99",
                        help="destination IP (default: %(default)s)")
    parser.add_argument("--port", type=int, default=5004,
                        help="UDP port (default: %(default)s)")
    parser.add_argument("--rate", type=int, default=16000,
                        help="sample rate in Hz (default: %(default)s)")
    parser.add_argument("--seconds", type=float, default=5.0,
                        help="duration (default: %(default)s)")
    parser.add_argument("--freq", type=float, default=440.0,
                        help="tone frequency in Hz (default: %(default)s)")
    parser.add_argument("--sdp", help="also write an SDP file for this stream")
    args = parser.parse_args()

    if args.sdp:
        write_sdp(args.sdp, args.dest, args.port, args.rate)

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        first_octet = socket.inet_aton(args.dest)[0]
        if 224 <= first_octet <= 239:
            sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 1)
    except OSError:
        pass

    samples_per_packet = max(1, int(args.rate * 0.02))
    packets = max(1, int(round(args.seconds / 0.02)))
    seq = 0
    ts = 0
    start = time.monotonic()

    for i in range(packets):
        phase = 2.0 * math.pi * args.freq / args.rate
        pcm = b"".join(
            struct.pack(">h", int(10000.0 * math.sin(phase * (i * samples_per_packet + k))))
            for k in range(samples_per_packet)
        )
        header = struct.pack(">BBHII", 0x80, 11, seq & 0xFFFF,
                             ts & 0xFFFFFFFF, 0x12345678)
        sock.sendto(header + pcm, (args.dest, args.port))
        seq += 1
        ts += samples_per_packet

        target = start + (i + 1) * 0.02
        delay = target - time.monotonic()
        if delay > 0:
            time.sleep(delay)

    sock.close()
    print(f"sent {seq} packets ({seq * samples_per_packet / args.rate:.2f} s) "
          f"to {args.dest}:{args.port}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
