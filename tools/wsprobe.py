#!/usr/bin/env python3
"""Minimal client for the ProdMesh Caption WebSocket API.

Deliberately dependency-free: it speaks enough RFC 6455 to connect, subscribe
and print. On a show network you cannot count on being able to pip install
anything, and this is the tool you reach for when a caption client is not
receiving what you think it should be.

    tools/wsprobe.py ws://10.0.1.42:8518/api/stream
    tools/wsprobe.py ws://host:8518/api/stream --channels 3,7 --events final
    tools/wsprobe.py ws://host:8518/api/stream --replay 0
    tools/wsprobe.py ws://host:8518/api/stream --raw
"""
import argparse
import base64
import json
import os
import socket
import struct
import sys
import time
from urllib.parse import urlparse

RESET = "\033[0m"
DIM = "\033[2m"


def color_for(ch):
    # Stable per-channel color so speakers are distinguishable in a terminal.
    return "\033[38;5;%dm" % (39 + (ch * 43) % 180)


def connect(url, timeout):
    u = urlparse(url)
    if u.scheme not in ("ws", "http"):
        sys.exit("only ws:// is supported (no TLS on the caption API)")
    host, port = u.hostname, u.port or 8518
    path = u.path or "/api/stream"
    sock = socket.create_connection((host, port), timeout=timeout)
    key = base64.b64encode(os.urandom(16)).decode()
    req = (
        f"GET {path} HTTP/1.1\r\n"
        f"Host: {host}:{port}\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        f"Sec-WebSocket-Key: {key}\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n"
    )
    sock.sendall(req.encode())
    buf = b""
    while b"\r\n\r\n" not in buf:
        chunk = sock.recv(4096)
        if not chunk:
            sys.exit("server closed during handshake")
        buf += chunk
    head, _, rest = buf.partition(b"\r\n\r\n")
    if b"101" not in head.split(b"\r\n")[0]:
        sys.exit("upgrade refused:\n" + head.decode(errors="replace"))
    return sock, rest


def send_text(sock, obj):
    payload = json.dumps(obj).encode()
    mask = os.urandom(4)
    n = len(payload)
    header = bytearray([0x81])  # FIN + text
    if n < 126:
        header.append(0x80 | n)
    elif n < 65536:
        header.append(0x80 | 126)
        header += struct.pack(">H", n)
    else:
        header.append(0x80 | 127)
        header += struct.pack(">Q", n)
    header += mask
    sock.sendall(bytes(header) + bytes(b ^ mask[i % 4] for i, b in enumerate(payload)))


def frames(sock, initial=b""):
    """Yields (opcode, payload). Handles fragmentation and control frames."""
    buf = bytearray(initial)

    def need(n):
        nonlocal buf
        while len(buf) < n:
            try:
                chunk = sock.recv(65536)
            except socket.timeout:
                continue  # quiet room, not a dead connection
            if not chunk:
                raise ConnectionError("server closed")
            buf += chunk

    frag_op, frag = None, bytearray()
    while True:
        need(2)
        b0, b1 = buf[0], buf[1]
        fin, opcode, masked = b0 & 0x80, b0 & 0x0F, b1 & 0x80
        ln = b1 & 0x7F
        pos = 2
        if ln == 126:
            need(4)
            ln = struct.unpack(">H", bytes(buf[2:4]))[0]
            pos = 4
        elif ln == 127:
            need(10)
            ln = struct.unpack(">Q", bytes(buf[2:10]))[0]
            pos = 10
        mask = b""
        if masked:
            need(pos + 4)
            mask = bytes(buf[pos:pos + 4])
            pos += 4
        need(pos + ln)
        data = bytes(buf[pos:pos + ln])
        del buf[:pos + ln]
        if mask:
            data = bytes(b ^ mask[i % 4] for i, b in enumerate(data))

        if opcode == 0x9:  # ping -> pong
            sock.sendall(b"\x8a" + bytes([0x80 | len(data)]) + os.urandom(4) + data)
            continue
        if opcode == 0x8:
            return
        if opcode == 0x0:  # continuation
            frag += data
            if fin:
                yield frag_op, bytes(frag)
                frag_op, frag = None, bytearray()
            continue
        if not fin:
            frag_op, frag = opcode, bytearray(data)
            continue
        yield opcode, data


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("url")
    ap.add_argument("--channels", default="all",
                    help="comma-separated channel ids (0-based, as sent by the "
                         "server) or 'all'")
    ap.add_argument("--events", default="",
                    help="comma-separated: partial,final,state,speech")
    ap.add_argument("--replay", type=int, default=None,
                    help="request everything after this seq on connect")
    ap.add_argument("--raw", action="store_true", help="print raw JSON")
    ap.add_argument("--timeout", type=float, default=5.0,
                    help="connect timeout in seconds")
    ap.add_argument("--duration", type=float, default=0.0,
                    help="stop after this many seconds (0 = run until Ctrl-C)")
    args = ap.parse_args()

    sock, rest = connect(args.url, args.timeout)
    sub = {"type": "subscribe", "id": 1}
    sub["channels"] = ("all" if args.channels == "all"
                       else [int(x) for x in args.channels.split(",") if x != ""])
    if args.events:
        sub["events"] = args.events.split(",")
    send_text(sock, sub)
    if args.replay is not None:
        send_text(sock, {"type": "replay", "since_seq": args.replay, "id": 2})

    names, last_tick = {}, time.time()
    deadline = time.time() + args.duration if args.duration else None
    # Short socket timeout so Ctrl-C and the deadline stay responsive, but a
    # quiet room is NOT a reason to disconnect — gaps between utterances are
    # normal and much longer than any sane socket timeout.
    sock.settimeout(0.5)
    try:
        for opcode, data in frames(sock, rest):
            if deadline and time.time() > deadline:
                break
            if opcode != 0x1:
                continue
            m = json.loads(data)
            if args.raw:
                print(json.dumps(m))
                continue
            t = m.get("type")
            if t == "welcome":
                print(f"{DIM}connected: {m['app']} {m['version']} "
                      f"proto {m['proto']} session {m['session_id']}{RESET}")
            elif t == "channels":
                names = {c["id"]: c["name"] for c in m["channels"]}
                print(f"{DIM}device {m['device']} · engine {m['backend']} · "
                      f"{len(names)} channels{RESET}")
                for cid, nm in sorted(names.items()):
                    print(f"{DIM}  ch {cid}: {color_for(cid)}{nm}{RESET}")
            elif t in ("partial", "final"):
                ch = m["ch"]
                who = names.get(ch, f"ch{ch}")
                conf = m.get("conf")
                tag = "  " if t == "final" else " ~"
                suffix = f"  {DIM}[{conf:.2f}]{RESET}" if conf is not None else ""
                body = m["text"] if t == "final" else f"{DIM}{m['text']}…{RESET}"
                print(f"{tag}{color_for(ch)}{who:>12}{RESET}  {body}{suffix}")
            elif t == "state":
                print(f"{DIM}  state ch{m.get('ch')}: {m.get('state')} "
                      f"{m.get('detail', '')}{RESET}")
            elif t == "speech":
                print(f"{DIM}  speech ch{m['ch']}: "
                      f"{'start' if m['speaking'] else 'stop'}{RESET}")
            elif t == "tick":
                last_tick = time.time()
            elif t in ("replay_begin", "replay_end", "subscribed", "pong"):
                print(f"{DIM}{json.dumps(m)}{RESET}")
            elif t == "error":
                print(f"{DIM}error: {m}{RESET}")
    except (KeyboardInterrupt, ConnectionError) as e:
        print(f"\n{DIM}{e or 'stopped'}{RESET}")
    finally:
        # Tick staleness is the health check: a crashed server looks exactly
        # like a quiet room otherwise.
        age = time.time() - last_tick
        if age > 12:
            print(f"{DIM}warning: no tick for {age:.0f}s — server may be "
                  f"stalled{RESET}")


if __name__ == "__main__":
    main()
