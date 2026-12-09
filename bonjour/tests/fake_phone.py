# SPDX-License-Identifier: GPL-3.0-or-later
# Fake phone for the wlcp-bonjour tests (stdlib only, run with python3 -I). Listens on 127.0.0.1 on an ephemeral port and
# writes the port to --port-file. Each connection: the first --refuse connections are reset at once (SO_LINGER 0); later
# ones read one HTTP request (up to the empty line), store it as <dir>/req-<n>.bin, reply 200 and close. Every accepted
# connection appends "<n> <monotonic time>" to <dir>/conns.txt. With --dead the port is bound and closed again, so nothing
# listens there (connections are refused).
import argparse
import os
import socket
import struct
import sys
import time


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dir", required=True)
    ap.add_argument("--port-file", required=True)
    ap.add_argument("--refuse", type=int, default=0)
    ap.add_argument("--dead", action="store_true")
    a = ap.parse_args()
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    if a.dead:
        s.close()
        with open(a.port_file, "w") as f:
            f.write("%d\n" % port)
        time.sleep(3600)
        return 0
    s.listen(8)
    with open(a.port_file, "w") as f:
        f.write("%d\n" % port)
    n = 0
    while True:
        c, _ = s.accept()
        n += 1
        with open(os.path.join(a.dir, "conns.txt"), "a") as f:
            f.write("%d %.3f\n" % (n, time.monotonic()))
        if n <= a.refuse:
            c.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
            c.close()
            continue
        c.settimeout(3)
        data = b""
        try:
            while b"\r\n\r\n" not in data and len(data) < 8192:
                chunk = c.recv(4096)
                if not chunk:
                    break
                data += chunk
        except socket.timeout:
            pass
        with open(os.path.join(a.dir, "req-%d.bin" % n), "wb") as f:
            f.write(data)
        try:
            c.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n")
        except OSError:
            pass
        c.close()


if __name__ == "__main__":
    sys.exit(main())
