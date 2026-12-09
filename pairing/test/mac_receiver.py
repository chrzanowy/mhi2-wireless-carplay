#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Test receiver on a Mac: an iPhone pairs with OUR pairing code (build/pair_cli) through the normal AirPlay 2 path.

The Mac is announced as an AirPlay 2 speaker ("WLCP Pair Test"). Pick it on the iPhone (Control Centre, audio output) on the same
Wi-Fi. The script logs every request and stops being useful after the first encrypted request: its job is to show that pair-setup,
pair-verify and the encrypted control channel of pairing/ work with a real iPhone. It plays no audio.

    python3 -I pairing/test/mac_receiver.py [--port 7100] [--mode transient|homekit] [--log FILE]

transient (default): what iOS does with a plain AirPlay 2 speaker: pair-setup M1..M4 with Flags 0x10 and code 3939, the SRP key is
the control-channel secret. homekit: transient pairing is not offered; the iPhone runs the full pair-setup M1..M6 (it asks for the
code: type 3939), then pair-verify, then the control channel from the verify secret (the CarPlay path).

Uses only the Python standard library, the macOS `dns-sd` tool and build/pair_cli (make SODIUM=build/sodium build/pair_cli).
Nothing is installed; the log holds the iPhone's name and addresses (private: it stays on this Mac).
Facts about AirPlay 2 receivers (feature bits, X-Apple-HKP values, /info keys) come from public descriptions of open receivers;
no code was copied.
"""
import argparse
import os
import plistlib
import socket
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
CLI = os.path.join(HERE, "..", "build", "pair_cli")
NAME = "WLCP Pair Test"
DEVICE_ID = "AA:BB:CC:00:57:01"           # made up, locally administered style; not a real adapter
SRCVERS = "366.0"

# Feature bits of an AirPlay 2 audio receiver: 9 audio, 14 MFi soft auth, 16-20 metadata/PCM/ALAC/AAC, 22 unencrypted audio,
# 30 unified advertising, 40 buffered audio, 41 PTP clock, 46 HomeKit pairing, 47 peer management, 48 transient pairing.
BITS_COMMON = [9, 14, 16, 17, 18, 19, 20, 22, 30, 40, 41, 46, 47]
STATUS_AUDIO_LINK = 0x4


NO_FP = False


def features(mode):
    bits = [b for b in BITS_COMMON if not (NO_FP and b == 14)] + ([48] if mode == "transient" else [])
    v = 0
    for b in bits:
        v |= 1 << b
    return v


def fhex(v):
    return "0x%X,0x%X" % (v & 0xFFFFFFFF, v >> 32) if v >> 32 else "0x%X" % v


class Log:
    def __init__(self, path):
        self.f = open(path, "a", buffering=1) if path else None
        self.lock = threading.Lock()

    def __call__(self, *a):
        line = time.strftime("%H:%M:%S ") + " ".join(str(x) for x in a)
        with self.lock:
            print(line, flush=True)
            if self.f:
                self.f.write(line + "\n")


class Pairing:
    """One pair_cli process for the whole run (it keeps the stored peer between connections)."""

    def __init__(self, log):
        self.p = subprocess.Popen([CLI], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)
        self.lock = threading.Lock()
        self.log = log
        self.transient = False
        _, self.pi, self.pk = self._ask("id", 1)[0].split()

    def _ask(self, line, n):
        self.p.stdin.write(line + "\n")
        self.p.stdin.flush()
        out = []
        for _ in range(n):
            r = self.p.stdout.readline()
            if not r:
                raise RuntimeError("pair_cli ended")
            out.append(r.strip())
        return out

    def step(self, kind, body):
        """setup/verify -> (reply, rc, failed, done, keys). pair_cli prints after a finished step: setup -> SHARED (+ KEYS when
        transient), verify -> KEYS."""
        with self.lock:
            if kind == "setup" and _state(body) == 1:                       # M1: Flags (TLV 0x13) bit 0x10 = transient
                fl = _tlv(body, 0x13)
                self.transient = bool(fl and fl[0] & 0x10)
            first = self._ask("%s %s" % (kind, body.hex()), 1)[0].split()
            rc, failed, done = int(first[1]), int(first[2]), int(first[3])
            out = bytes.fromhex(first[4]) if len(first) > 4 else b""
            keys = False
            if done:
                extra = (2 if self.transient else 1) if kind == "setup" else 1
                lines = [self.p.stdout.readline().strip() for _ in range(extra)]
                keys = any(l.startswith("KEYS") for l in lines)
            return out, rc, failed, done, keys

    def seal(self, data):
        with self.lock:
            return bytes.fromhex(self._ask("seal %s" % data.hex(), 1)[0].split()[1])

    def open(self, frame):
        with self.lock:
            parts = self._ask("open %s" % frame.hex(), 1)[0].split()
            return int(parts[1]), bytes.fromhex(parts[2]) if len(parts) > 2 else b""


def _tlv(b, typ):
    i = 0
    while i + 2 <= len(b):
        t, l = b[i], b[i + 1]
        if t == typ:
            return b[i + 2:i + 2 + l]
        i += 2 + l
    return b""


def _state(b):
    s = _tlv(b, 6)
    return s[0] if s else 0


def tlv_items(b):
    i, out = 0, []
    while i + 2 <= len(b):
        t, l = b[i], b[i + 1]
        out.append((t, l))
        i += 2 + l
    return out


class Conn:
    def __init__(self, sock):
        self.s, self.buf = sock, b""

    def need(self, n):
        while len(self.buf) < n:
            d = self.s.recv(65536)
            if not d:
                return False
            self.buf += d
        return True

    def take(self, n):
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def read_http(self):
        while b"\r\n\r\n" not in self.buf:
            d = self.s.recv(65536)
            if not d:
                return None
            self.buf += d
        head, self.buf = self.buf.split(b"\r\n\r\n", 1)
        lines = head.decode("latin-1").split("\r\n")
        hdr = {}
        for l in lines[1:]:
            k, _, v = l.partition(":")
            hdr[k.strip().lower()] = v.strip()
        n = int(hdr.get("content-length", "0") or 0)
        if not self.need(n):
            return None
        return lines[0], hdr, self.take(n)


def reply(code, text, hdr, body=b"", ctype=None, proto="RTSP/1.0"):
    h = ["%s %d %s" % (proto, code, text), "Server: AirTunes/%s" % SRCVERS]
    if "cseq" in hdr:
        h.append("CSeq: %s" % hdr["cseq"])
    if ctype:
        h.append("Content-Type: %s" % ctype)
    h.append("Content-Length: %d" % len(body))
    return ("\r\n".join(h) + "\r\n\r\n").encode() + body


def info_plist(pair, mode):
    d = {
        "deviceID": DEVICE_ID, "features": features(mode), "statusFlags": STATUS_AUDIO_LINK, "model": "WLCPTest1,1",
        "manufacturer": "wlcp test", "name": NAME, "pi": pair.pi, "pk": bytes.fromhex(pair.pk), "protocolVersion": "1.1",
        "sourceVersion": SRCVERS, "keepAliveLowPower": True, "keepAliveSendStatsAsBody": True,
        "audioLatencies": [{"inputLatencyMicros": 0, "outputLatencyMicros": 400000}],
    }
    return plistlib.dumps(d, fmt=plistlib.FMT_BINARY)


def handle(conn, addr, pair, mode, log):
    log("connect", addr)
    cn = Conn(conn)
    encrypted = False
    try:
        while not encrypted:
            m = cn.read_http()
            if m is None:
                return
            req, hdr, body = m
            proto = "HTTP/1.1" if req.endswith("HTTP/1.1") else "RTSP/1.0"
            log("<-", req, "| HKP", hdr.get("x-apple-hkp"), "| CT", hdr.get("content-type"), "| UA", hdr.get("user-agent"), "|", len(body), "bytes")
            path = req.split()[1] if len(req.split()) > 1 else ""
            if path == "/info":
                conn.sendall(reply(200, "OK", hdr, info_plist(pair, mode), "application/x-apple-binary-plist", proto))
            elif path in ("/pair-setup", "/pair-verify"):
                kind = "setup" if path == "/pair-setup" else "verify"
                items = tlv_items(body)
                log("   TLV in (type,len):", items)
                out, rc, failed, done, keys = pair.step(kind, body)
                log("   %s: rc %d failed %d done %d keys %s, TLV out:" % (kind, rc, failed, done, keys), tlv_items(out))
                conn.sendall(reply(200, "OK", hdr, out, "application/pairing+tlv8", proto))
                if keys:
                    encrypted = True
                    log("   *** %s complete: the control channel is encrypted from now on" % kind)
            else:
                conn.sendall(reply(200, "OK", hdr, b"", None, proto))
        conn.settimeout(60)
        while True:
            if not cn.need(2):
                return
            n = cn.buf[0] | cn.buf[1] << 8
            if not cn.need(n + 18):
                return
            frame = cn.take(n + 18)
            rc, pt = pair.open(frame)
            if rc != 0:
                log("   !!! encrypted frame did NOT open (rc %d): keys or framing wrong" % rc)
                return
            head = pt.split(b"\r\n\r\n", 1)[0].decode("latin-1", "replace")
            log("   *** decrypted request OK:", head.splitlines()[0] if head else "(empty)", "| %d bytes" % len(pt))
            for l in head.splitlines()[1:]:
                log("       ", l)
            first = head.splitlines()[0] if head else ""
            hdr = {}
            for l in head.splitlines()[1:]:
                k, _, v = l.partition(":")
                hdr[k.strip().lower()] = v.strip()
            if " /info " in first:
                conn.sendall(pair.seal(reply(200, "OK", hdr, info_plist(pair, mode), "application/x-apple-binary-plist")))
                log("   -> encrypted /info reply sent")
            elif " /fp-setup " in first:
                # Not FairPlay: 142 zero bytes, the length of a first-phase reply. If a second /fp-setup follows, the iPhone decrypted
                # and parsed our encrypted reply (the content itself is meaningless and will be rejected later).
                body = pt.split(b"\r\n\r\n", 1)[1] if b"\r\n\r\n" in pt else b""
                mode_b = body[14] if len(body) > 14 else 0
                # public frame header of a phase-1 reply: "FPLY", version 3, 1, phase 2, length 0x82; byte 14 echoes the mode
                fp = bytearray(142); fp[:12] = b"FPLY\x03\x01\x02\x00\x00\x00\x00\x82"; fp[12:14] = b"\x02\x00"; fp[14] = mode_b
                log("   fp-setup request phase %s mode %s" % (body[6] if len(body) > 6 else "?", mode_b))
                conn.sendall(pair.seal(reply(200, "OK", hdr, bytes(fp), "application/octet-stream")))
                log("   -> encrypted 200 with a dummy 142-byte body sent (tests our sealing direction only)")
            elif first.startswith(("SETUP", "GET_PARAMETER", "SET_PARAMETER", "RECORD", "FLUSH", "SETPEERS", "OPTIONS", "POST /feedback", "POST /command")):
                conn.sendall(pair.seal(reply(200, "OK", hdr)))
                log("   -> encrypted 200 sent (empty): if the iPhone sends another request, it read our encrypted reply")
            else:
                conn.sendall(pair.seal(reply(501, "Not Implemented", hdr)))
                log("   -> encrypted 501 sent")
    except (OSError, RuntimeError) as e:
        log("connection ended:", e)
    finally:
        conn.close()
        log("closed", addr)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=7100)
    ap.add_argument("--mode", choices=["transient", "homekit"], default="transient")
    ap.add_argument("--no-fp", action="store_true", help="drop feature bit 14 (FairPlay): the iPhone should skip /fp-setup")
    ap.add_argument("--log", default="mac-receiver-%s.log" % time.strftime("%Y%m%d-%H%M%S"))
    a = ap.parse_args()
    global NO_FP
    NO_FP = a.no_fp
    if not os.access(CLI, os.X_OK):
        sys.exit("build/pair_cli missing: cd pairing && make SODIUM=build/sodium build/pair_cli")
    log = Log(a.log)
    pair = Pairing(log)
    ft = features(a.mode)
    txt = ["acl=0", "deviceid=%s" % DEVICE_ID, "features=%s" % fhex(ft), "flags=0x%X" % STATUS_AUDIO_LINK, "model=WLCPTest1,1",
           "manufacturer=wlcp test", "protovers=1.1", "srcvers=%s" % SRCVERS, "pi=%s" % pair.pi, "pk=%s" % pair.pk,
           "gid=%s" % pair.pi, "gcgl=0", "rsf=0x0", "ch=2", "cn=0,1,2", "sf=0x%X" % STATUS_AUDIO_LINK]
    log("mode", a.mode, "features", fhex(ft), "port", a.port, "pairing id", pair.pi, "log", a.log)
    reg = subprocess.Popen(["dns-sd", "-R", NAME, "_airplay._tcp", "local", str(a.port)] + txt, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    s = socket.socket(socket.AF_INET6, socket.SOCK_STREAM)
    s.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 0)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("::", a.port))
    s.listen(8)
    log("announced as '%s' (_airplay._tcp). On the iPhone: Control Centre > audio output > %s. Ctrl-C ends." % (NAME, NAME))
    try:
        while True:
            c, ad = s.accept()
            threading.Thread(target=handle, args=(c, ad, pair, a.mode, log), daemon=True).start()
    except KeyboardInterrupt:
        pass
    finally:
        reg.terminate()
        pair.p.terminate()


if __name__ == "__main__":
    main()
