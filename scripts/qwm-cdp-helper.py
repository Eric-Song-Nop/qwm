#!/usr/bin/env python3
"""
On-demand Chromium CDP semantic anchor extractor for qwm.
Connects to local Chromium DevTools HTTP /json endpoint (pure stdlib, zero external deps).
Emits TSV lines: x\ty\tw\th\trole\tname
"""
import argparse
import base64
import hashlib
import json
import os
import socket
import struct
import sys
import urllib.request


def ws_eval_js(ws_url: str, expression: str):
    # Parse ws://host:port/path
    assert ws_url.startswith("ws://")
    rest = ws_url[5:]
    hostport, path = rest.split("/", 1)
    path = "/" + path
    host, port_s = hostport.split(":")
    port = int(port_s)

    s = socket.create_connection((host, port), timeout=2.0)
    try:
        key = base64.b64encode(os.urandom(16)).decode("ascii")
        req = (
            f"GET {path} HTTP/1.1\r\n"
            f"Host: {host}:{port}\r\n"
            f"Upgrade: websocket\r\n"
            f"Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            f"Sec-WebSocket-Version: 13\r\n\r\n"
        ).encode("ascii")
        s.sendall(req)
        resp = b""
        while b"\r\n\r\n" not in resp:
            chunk = s.recv(4096)
            if not chunk:
                return None
            resp += chunk

        payload = json.dumps({
            "id": 1,
            "method": "Runtime.evaluate",
            "params": {"expression": expression, "returnByValue": True},
        }).encode("utf-8")

        # Client-to-server masked text frame
        mask = os.urandom(4)
        hdr = bytearray([0x81])
        plen = len(payload)
        if plen < 126:
            hdr.append(0x80 | plen)
        elif plen < 65536:
            hdr.append(0x80 | 126)
            hdr.extend(struct.pack("!H", plen))
        else:
            hdr.append(0x80 | 127)
            hdr.extend(struct.pack("!Q", plen))
        hdr.extend(mask)
        masked = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
        s.sendall(bytes(hdr) + masked)

        # Read reply frame
        buf = resp.split(b"\r\n\r\n", 1)[1]
        while len(buf) < 2:
            buf += s.recv(4096)
        b1 = buf[1] & 0x7F
        idx = 2
        if b1 == 126:
            while len(buf) < 4:
                buf += s.recv(4096)
            mlen = struct.unpack("!H", buf[2:4])[0]
            idx = 4
        elif b1 == 127:
            while len(buf) < 10:
                buf += s.recv(4096)
            mlen = struct.unpack("!Q", buf[2:10])[0]
            idx = 10
        else:
            mlen = b1
        while len(buf) < idx + mlen:
            chunk = s.recv(65536)
            if not chunk:
                break
            buf += chunk
        data = json.loads(buf[idx:idx + mlen].decode("utf-8"))
        return data.get("result", {}).get("result", {}).get("value")
    finally:
        s.close()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, required=True)
    args = ap.parse_args()

    try:
        with urllib.request.urlopen(f"http://127.0.0.1:{args.port}/json", timeout=1.5) as r:
            targets = json.loads(r.read().decode("utf-8"))
    except Exception:
        return 1

    js = (
        "Array.from(document.querySelectorAll('button,a,input,textarea,select,[role=button]'))"
        ".slice(0,64).map(el=>{const r=el.getBoundingClientRect();"
        "return {x:Math.round(r.left+window.screenX),y:Math.round(r.top+window.screenY),"
        "w:Math.round(r.width),h:Math.round(r.height),"
        "role:(el.getAttribute('role')||el.tagName||'el').toLowerCase(),"
        "name:(el.innerText||el.value||el.getAttribute('aria-label')||el.name||el.id||'').trim().slice(0,60)};})"
        ".filter(o=>o.w>0&&o.h>0)"
    )

    found = False
    for t in targets:
        if t.get("type") == "page" and t.get("webSocketDebuggerUrl"):
            try:
                nodes = ws_eval_js(t["webSocketDebuggerUrl"], js)
                if isinstance(nodes, list):
                    found = True
                    for n in nodes:
                        role = str(n.get("role", "node")).replace("\t", " ").replace("\n", " ")[:20]
                        name = str(n.get("name", "")).replace("\t", " ").replace("\n", " ")[:60]
                        sys.stdout.write(f"{int(n['x'])}\t{int(n['y'])}\t{int(n['w'])}\t{int(n['h'])}\t{role}\t{name}\n")
            except Exception:
                continue
    return 0 if found else 1


if __name__ == "__main__":
    sys.exit(main())
