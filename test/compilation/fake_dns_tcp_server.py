#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Fake DNS server for the AOT DNS-over-TCP regression in test_compilation.sh:
# every UDP reply sets the TC (truncated) bit with no answers, and the TCP
# listener answers the same query with a full A record (203.0.113.77).
import socket
import struct
import sys
import threading
import time

PORT = int(sys.argv[1])
ADDR = "127.0.0.1"
ANSWER_IP = "203.0.113.77"


def qend(msg):
    off = 12
    while off < len(msg):
        l = msg[off]
        if l == 0:
            off += 1
            break
        off += 1 + l
    return min(off + 4, len(msg))


def udp_loop(u):
    while True:
        try:
            data, addr = u.recvfrom(2048)
        except OSError:
            return
        if len(data) < 12:
            continue
        body = data[:2] + struct.pack(">HHHHH", 0x8380, 1, 0, 0, 0) + data[12:qend(data)]
        u.sendto(body, addr)


def tcp_loop(t):
    while True:
        try:
            conn, _ = t.accept()
        except OSError:
            return
        with conn:
            try:
                hdr = conn.recv(2)
                if len(hdr) != 2:
                    continue
                qlen = struct.unpack(">H", hdr)[0]
                q = b""
                while len(q) < qlen:
                    c = conn.recv(qlen - len(q))
                    if not c:
                        break
                    q += c
                if len(q) < 12:
                    continue
                ans = b"\xc0\x0c" + struct.pack(">HHIH", 1, 1, 60, 4) + socket.inet_aton(ANSWER_IP)
                body = q[:2] + struct.pack(">HHHHH", 0x8180, 1, 1, 0, 0) + q[12:qend(q)] + ans
                conn.sendall(struct.pack(">H", len(body)) + body)
            except OSError:
                pass


u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
u.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
u.bind((ADDR, PORT))
t = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
t.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
t.bind((ADDR, PORT))
t.listen(4)
threading.Thread(target=udp_loop, args=(u,), daemon=True).start()
threading.Thread(target=tcp_loop, args=(t,), daemon=True).start()
print("ready", flush=True)
while True:
    time.sleep(1)
