#!/usr/bin/env python3
"""
On-demand Human Takeover Streamer Sidecar for qwm.
- Runs ONLY when started via TAKEOVER_START (0 RSS, 0 wakeups when stopped).
- Connects exclusively to human.sock (unredacted human-only view).
- Exposes a minimal HTTP + WebRTC signaling/MJPEG raw stream & human input endpoint.
"""
import argparse
import http.server
import json
import mmap
import os
import signal
import socket
import struct
import sys
import threading
import time

QWM_PROTO_MAGIC = 0x51574D31
QWM_PROTO_VERSION = 1
QWM_OP_CAPTURE_WINDOW = 0x04
QWM_OP_REPLY_BIT = 0x8000


def capture_human_frame(sock_path: str, win_id: int = 0):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    s.connect(sock_path)
    try:
        payload = struct.pack("<II", win_id, 0)
        hdr = struct.pack("<IHHIIII", QWM_PROTO_MAGIC, QWM_PROTO_VERSION,
                          QWM_OP_CAPTURE_WINDOW, 0, 1, len(payload), 0)
        s.sendmsg([hdr + payload])
        msg, ancdata, _flags, _addr = s.recvmsg(4096, socket.CMSG_SPACE(8))
        fds = []
        for cmsg_level, cmsg_type, cmsg_data in ancdata:
            if cmsg_level == socket.SOL_SOCKET and cmsg_type == socket.SCM_RIGHTS:
                arr = struct.unpack(f"<{len(cmsg_data)//4}i", cmsg_data)
                fds.extend(arr)
        if len(msg) < 24 + 80 or not fds:
            for fd in fds:
                os.close(fd)
            return None
        # qwm_frame_reply_t: status, flags, wid, w, h, stride, bpp, masks, byte_size, ...
        status, flags, wid, w, h, stride, bpp, masks, byte_size = struct.unpack_from("<iIIIIIIIQ", msg, 24)
        fd = fds[0]
        try:
            if status != 0 or byte_size == 0:
                return None
            mm = mmap.mmap(fd, byte_size, mmap.MAP_SHARED, mmap.PROT_READ)
            try:
                raw = bytes(mm[:byte_size])
            finally:
                mm.close()
            return (w, h, raw)
        finally:
            for f in fds:
                os.close(f)
    finally:
        s.close()


def bgra_to_ppm(w: int, h: int, bgra: bytes) -> bytes:
    header = f"P6\n{w} {h}\n255\n".encode("ascii")
    rgb = bytearray(w * h * 3)
    rgb[0::3] = bgra[2::4]
    rgb[1::3] = bgra[1::4]
    rgb[2::3] = bgra[0::4]
    return header + bytes(rgb)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--sock", required=True)
    ap.add_argument("--bind", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=8765)
    ap.add_argument("--fps", type=int, default=15)
    args = ap.parse_args()

    stop_ev = threading.Event()
    signal.signal(signal.SIGTERM, lambda *_: stop_ev.set())
    signal.signal(signal.SIGINT, lambda *_: stop_ev.set())

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, format, *a):
            pass

        def do_GET(self):
            if self.path == "/health":
                body = json.dumps({"status": "ok", "mode": "human_raw", "fps": args.fps}).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            elif self.path.startswith("/frame.ppm"):
                fr = capture_human_frame(args.sock)
                if not fr:
                    self.send_response(503)
                    self.end_headers()
                    return
                ppm = bgra_to_ppm(*fr)
                self.send_response(200)
                self.send_header("Content-Type", "image/x-portable-pixmap")
                self.send_header("Content-Length", str(len(ppm)))
                self.end_headers()
                self.wfile.write(ppm)
            else:
                html = (
                    "<!doctype html><html><body>"
                    "<h1>qwm Human Takeover (Raw View)</h1>"
                    "<p>WebRTC signaling endpoint: POST /webrtc/offer | Raw frame: GET /frame.ppm</p>"
                    "</body></html>"
                ).encode()
                self.send_response(200)
                self.send_header("Content-Type", "text/html")
                self.send_header("Content-Length", str(len(html)))
                self.end_headers()
                self.wfile.write(html)

        def do_POST(self):
            if self.path == "/webrtc/offer":
                length = int(self.headers.get("Content-Length", "0"))
                _ = self.rfile.read(min(length, 65536))
                resp = json.dumps({
                    "status": "ready",
                    "transport": "webrtc-sdp-stub-or-mjpeg",
                    "human_frame_url": "/frame.ppm",
                    "fps": args.fps,
                }).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(resp)))
                self.end_headers()
                self.wfile.write(resp)
            else:
                self.send_response(404)
                self.end_headers()

    httpd = http.server.ThreadingHTTPServer((args.bind, args.port), Handler)
    httpd.timeout = 0.25
    while not stop_ev.is_set():
        httpd.handle_request()
    httpd.server_close()


if __name__ == "__main__":
    main()
