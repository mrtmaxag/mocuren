#!/usr/bin/env python3
"""Small local media server for the ESP32 speaker.

Serves every .wav file in one directory by name over HTTP/1.1:

  GET /files          JSON list with format metadata (+ CORS for the web UI)
  GET /<name>.wav     the file, with Content-Length and Range (resume) support
  GET /               a simple HTML index page

The ESP32 WAV client requires 16 kHz mono 16-bit PCM. Files that do not match
are still listed but marked playable=false. This server is not a streaming or
TTS server: every file is finite and is served once per GET.

Example:
    python3 tools/media_server.py --dir ~/audio --port 9000
    # set the ESP base URL to http://<pc-ip>:9000/
"""

import argparse
import html
import json
import os
import struct
import sys
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

CHUNK = 64 * 1024
MAX_HEADER_SCAN = 64 * 1024


def _read_fmt(f, size):
    """Read and parse a fmt chunk; returns a dict or None."""
    if size < 16:
        return None
    data = f.read(size)
    if len(data) != size:
        return None
    tag, channels, rate, byte_rate, _block_align, bits = struct.unpack_from(
        "<HHIIHH", data, 0)
    fmt = tag
    if tag == 0xFFFE and size >= 40:
        # WAVE_FORMAT_EXTENSIBLE: first two bytes of the SubFormat GUID.
        fmt = struct.unpack_from("<H", data, 24)[0]
    return {
        "tag": fmt,
        "channels": channels,
        "rate": rate,
        "byte_rate": byte_rate,
        "bits": bits,
    }


def wav_meta(path):
    """Return metadata for a WAV file without loading its audio data."""
    info = {
        "size": os.path.getsize(path),
        "rate": None,
        "channels": None,
        "bits": None,
        "duration_s": None,
        "playable": False,
        "error": None,
    }
    try:
        with open(path, "rb") as f:
            head = f.read(12)
            if len(head) != 12 or head[:4] != b"RIFF" or head[8:12] != b"WAVE":
                info["error"] = "not a RIFF/WAVE file"
                return info
            fmt = None
            data_size = None
            scanned = 12
            while scanned < MAX_HEADER_SCAN:
                ch = f.read(8)
                if len(ch) != 8:
                    break
                cid = ch[:4]
                size = struct.unpack_from("<I", ch, 4)[0]
                scanned += 8
                if cid == b"fmt ":
                    fmt = _read_fmt(f, size)
                    if fmt is None:
                        info["error"] = "bad fmt chunk"
                        return info
                    pad = size & 1
                    if pad:
                        f.seek(1, os.SEEK_CUR)
                    scanned += size + pad
                elif cid == b"data":
                    data_size = size
                    break
                else:
                    f.seek(size + (size & 1), os.SEEK_CUR)
                    scanned += size + (size & 1)
    except OSError as exc:
        info["error"] = str(exc)
        return info

    if fmt is None:
        info["error"] = "missing fmt chunk"
        return info
    if data_size is None:
        info["error"] = "missing data chunk"
        return info

    info["rate"] = fmt["rate"]
    info["channels"] = fmt["channels"]
    info["bits"] = fmt["bits"]
    if fmt["byte_rate"] > 0 and data_size not in (0, 0xFFFFFFFF):
        info["duration_s"] = round(data_size / fmt["byte_rate"], 3)
    # Mirrors the ESP32 WAV parser: PCM, 16 kHz, mono, 16-bit, finite data.
    info["playable"] = (
        fmt["tag"] == 1
        and fmt["channels"] == 1
        and fmt["rate"] == 16000
        and fmt["bits"] == 16
        and 0 < data_size != 0xFFFFFFFF
    )
    if not info["playable"]:
        info["error"] = "need PCM 16 kHz mono s16 with a finite data chunk"
    return info


def scan_files(directory):
    files = []
    for entry in os.scandir(directory):
        if not entry.is_file() or not entry.name.lower().endswith(".wav"):
            continue
        if entry.name.startswith("."):
            continue
        meta = wav_meta(entry.path)
        meta["name"] = entry.name
        files.append(meta)
    files.sort(key=lambda m: m["name"].casefold())
    return files


class MediaHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "ESP32Media/1.0"

    def log_message(self, fmt, *args):
        sys.stderr.write("%s - %s\n" % (self.address_string(), fmt % args))

    def _cors(self):
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Access-Control-Allow-Methods", "GET, HEAD, OPTIONS")
        self.send_header("Access-Control-Allow-Headers", "Range, Content-Type")
        self.send_header(
            "Access-Control-Expose-Headers",
            "Content-Range, Accept-Ranges, Content-Length",
        )

    def _json(self, obj, head_only=False):
        body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self._cors()
        self.end_headers()
        if not head_only:
            self.wfile.write(body)

    def do_OPTIONS(self):
        self.send_response(204)
        self.send_header("Content-Length", "0")
        self._cors()
        self.end_headers()

    def do_HEAD(self):
        self._handle(head_only=True)

    def do_GET(self):
        self._handle(head_only=False)

    def _handle(self, head_only):
        path = urllib.parse.urlsplit(self.path).path
        try:
            decoded = urllib.parse.unquote(path)
        except Exception:
            self.send_error(400, "bad URL")
            return

        if decoded in ("/", ""):
            self._index(head_only)
            return
        if decoded in ("/files", "/files/"):
            files = scan_files(self.server.directory)
            self._json({"files": files}, head_only)
            return

        name = decoded[1:]
        if (
            not name
            or "/" in name
            or "\\" in name
            or name in (".", "..")
            or not name.lower().endswith(".wav")
        ):
            self.send_error(404, "no such file")
            return
        path_on_disk = os.path.join(self.server.directory, name)
        if os.path.basename(path_on_disk) != name or not os.path.isfile(path_on_disk):
            self.send_error(404, "no such file")
            return
        self._file(path_on_disk, head_only)

    def _index(self, head_only):
        files = scan_files(self.server.directory)
        rows = []
        for meta in files:
            name = meta["name"]
            note = ""
            if meta["duration_s"] is not None:
                note = " — %.1f s" % meta["duration_s"]
            if not meta["playable"]:
                note += " (not 16 kHz mono s16)"
            href = "/" + urllib.parse.quote(name)
            rows.append(
                "<li><a href='%s'>%s</a>%s</li>"
                % (html.escape(href, quote=True), html.escape(name), note)
            )
        body = (
            "<!doctype html><html><head><meta charset='utf-8'>"
            "<title>ESP32 media server</title>"
            "<style>body{font-family:system-ui,sans-serif;margin:1.5rem}"
            "code{background:#eee;padding:.15rem .35rem}</style></head><body>"
            "<h1>ESP32 media server</h1>"
            "<p>Base URL for the ESP: <code>http://%s:%d/</code></p>"
            "<p>Machine-readable list: <a href='/files'><code>/files</code></a>"
            " (JSON, CORS enabled).</p>"
            "<ul>%s</ul>"
            "<p>Files must be PCM 16 kHz mono 16-bit WAV. Range requests are "
            "supported, so the ESP can resume after a dropped connection.</p>"
            "</body></html>"
            % (
                html.escape(self.headers.get("Host", "host")),
                self.server.server_port,
                "".join(rows) or "<li>no .wav files found</li>",
            )
        ).encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self._cors()
        self.end_headers()
        if not head_only:
            self.wfile.write(body)

    def _range(self, size):
        """Parse a single Range header. Returns (status, start, end) or None."""
        header = self.headers.get("Range")
        if not header:
            return (200, 0, size - 1) if size > 0 else (200, 0, -1)
        header = header.strip()
        if not header.startswith("bytes="):
            return None
        spec = header[6:].split(",", 1)[0].strip()
        if "-" not in spec:
            return None
        first, last = spec.split("-", 1)
        try:
            if first == "":
                if last == "":
                    return None
                suffix = int(last)
                if suffix <= 0:
                    return None
                start = max(0, size - suffix)
                end = size - 1
            else:
                start = int(first)
                end = int(last) if last else size - 1
                if start < 0 or end < start or start >= size:
                    return None
                end = min(end, size - 1)
        except ValueError:
            return None
        return (206, start, end)

    def _file(self, path, head_only):
        size = os.path.getsize(path)
        rng = self._range(size)
        if rng is None:
            self.send_response(416)
            self.send_header("Content-Range", "bytes */%d" % size)
            self.send_header("Content-Length", "0")
            self._cors()
            self.end_headers()
            return
        status, start, end = rng
        length = max(0, end - start + 1)
        self.send_response(status)
        self.send_header("Content-Type", "audio/wav")
        self.send_header("Content-Length", str(length))
        self.send_header("Accept-Ranges", "bytes")
        if status == 206:
            self.send_header(
                "Content-Range", "bytes %d-%d/%d" % (start, end, size)
            )
        self.send_header("Cache-Control", "no-store")
        self._cors()
        self.end_headers()
        if head_only or length == 0:
            return
        try:
            with open(path, "rb") as f:
                f.seek(start)
                remaining = length
                while remaining > 0:
                    block = f.read(min(CHUNK, remaining))
                    if not block:
                        break
                    self.wfile.write(block)
                    remaining -= len(block)
        except (BrokenPipeError, ConnectionResetError):
            pass


class MediaServer(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, addr, handler, directory):
        super().__init__(addr, handler)
        self.directory = directory


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dir", default=".", help="directory with .wav files")
    parser.add_argument("--port", type=int, default=9000, help="TCP port")
    parser.add_argument("--bind", default="0.0.0.0", help="bind address")
    args = parser.parse_args()

    directory = os.path.abspath(args.dir)
    if not os.path.isdir(directory):
        parser.error("not a directory: %s" % directory)

    files = scan_files(directory)
    server = MediaServer((args.bind, args.port), MediaHandler, directory)
    print("Serving %d WAV file(s) from %s" % (len(files), directory))
    print("  file list: http://<this-pc-ip>:%d/files" % args.port)
    print("  base URL:  http://<this-pc-ip>:%d/" % args.port)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()


if __name__ == "__main__":
    main()
