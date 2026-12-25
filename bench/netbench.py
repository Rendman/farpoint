#!/usr/bin/env python3
"""Minimal LAN benchmark for the Farpoint bench (stands in for iperf3).

Standard library only, so it runs unmodified on Farstation. One side runs a
server; the other runs the client, which drives every test through a TCP
control connection on the same port.

    python3 netbench.py server [--port 5201] [--lifetime 300]
    python3 netbench.py client HOST [--port 5201] [--out result.json]

Client tests, in order:

* udp_rtt      - 1000 small UDP echoes, 2 ms apart: RTT median/p95/p99/max
                 and loss (the path input and control messages take);
* tcp_up/down  - 5 s bulk TCP each way: throughput (Mb/s);
* udp_stream_* - paced one-way UDP at video-like rates (1200-byte datagrams,
                 even spacing): loss, reordering, duplicates and RFC 3550
                 interarrival jitter, measured by the receiver.

Python is not a packet generator: pacing above a few hundred Mb/s, or on a
slow CPU, may fall short. Each stream result reports the rate actually sent.
"""

from __future__ import annotations

import argparse
import json
import platform
import socket
import socketserver
import statistics
import struct
import sys
import threading
import time

PORT = 5201
PKT = struct.Struct("!IQ")          # sequence number, sender monotonic ns
DGRAM = 1200                        # typical streaming payload size
CHUNK = 1 << 20


def now_ns() -> int:
    return time.monotonic_ns()


def pct(v: list[float], p: float) -> float | None:
    if not v:
        return None
    s = sorted(v)
    k = (len(s) - 1) * p / 100
    lo, hi = int(k), min(int(k) + 1, len(s) - 1)
    return s[lo] + (s[hi] - s[lo]) * (k - lo)


def r3(x):
    return None if x is None else round(x, 3)


# --------------------------------------------------------------------------- server

class UdpState:
    """UDP socket shared by the echo and stream-receive tests."""

    def __init__(self, port: int):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8 << 20)
        self.sock.bind(("", port))
        self.mode = "echo"
        self.lock = threading.Lock()
        self.arrivals: list[tuple[int, int, int]] = []  # (seq, sent_ns, recv_ns)
        threading.Thread(target=self.loop, daemon=True).start()

    def loop(self):
        while True:
            data, addr = self.sock.recvfrom(65535)
            if self.mode == "echo":
                self.sock.sendto(data, addr)
            elif len(data) >= PKT.size:
                seq, sent = PKT.unpack_from(data)
                with self.lock:
                    self.arrivals.append((seq, sent, now_ns()))


def stream_stats(arrivals: list[tuple[int, int, int]], expected: int) -> dict:
    seqs = [a[0] for a in arrivals]
    unique = set(seqs)
    reordered = sum(1 for x, y in zip(seqs, seqs[1:]) if y < x)
    # RFC 3550 interarrival jitter on relative transit times (clock offset cancels).
    j = 0.0
    prev = None
    for seq, sent, recv in sorted(arrivals, key=lambda a: a[2]):
        transit = recv - sent
        if prev is not None:
            j += (abs(transit - prev) - j) / 16
        prev = transit
    gaps = [(b[2] - a[2]) / 1e6 for a, b in zip(arrivals, arrivals[1:])]
    return {"expected": expected, "received": len(arrivals), "unique": len(unique),
            "lost": expected - len(unique), "loss_pct": r3(100 * (expected - len(unique)) / expected) if expected else None,
            "duplicates": len(seqs) - len(unique), "reordered": reordered,
            "jitter_ms": r3(j / 1e6), "max_gap_ms": r3(max(gaps) if gaps else None)}


def run_server(port: int, lifetime: float) -> int:
    udp = UdpState(port)

    class Handler(socketserver.StreamRequestHandler):
        def handle(self):
            for line in self.rfile:
                cmd = json.loads(line)
                op = cmd["op"]
                if op == "recv":                      # client -> server bulk
                    total, t0 = 0, time.monotonic()
                    remaining = cmd["bytes"]
                    while remaining > 0:
                        # Read via rfile: its buffer may already hold the start
                        # of the payload that arrived with the command line.
                        b = self.rfile.read1(min(CHUNK, remaining))
                        if not b:
                            break
                        total += len(b)
                        remaining -= len(b)
                    reply = {"bytes": total, "seconds": time.monotonic() - t0}
                elif op == "send":                    # server -> client bulk
                    buf = b"\0" * CHUNK
                    end = time.monotonic() + cmd["seconds"]
                    sent = 0
                    while time.monotonic() < end:
                        self.request.sendall(buf)
                        sent += len(buf)
                    reply = {"bytes": sent}
                    self.wfile.write(b"END" + json.dumps(reply).encode() + b"\n")
                    continue
                elif op == "stream_begin":
                    with udp.lock:
                        udp.arrivals = []
                    udp.mode = "count"
                    reply = {"ok": True}
                elif op == "stream_end":
                    time.sleep(0.3)                   # let stragglers arrive
                    udp.mode = "echo"
                    with udp.lock:
                        reply = stream_stats(udp.arrivals, cmd["expected"])
                elif op == "info":
                    reply = {"host": platform.node(), "python": platform.python_version()}
                else:
                    reply = {"error": f"unknown op {op}"}
                self.wfile.write(json.dumps(reply).encode() + b"\n")
                self.wfile.flush()

    class Server(socketserver.ThreadingTCPServer):
        allow_reuse_address = True
        daemon_threads = True

    srv = Server(("", port), Handler)
    threading.Timer(lifetime, srv.shutdown).start()  # never outlive the bench run
    print(f"netbench server on :{port} (tcp+udp) for {lifetime:.0f}s", flush=True)
    srv.serve_forever()
    return 0


# --------------------------------------------------------------------------- client

class Control:
    def __init__(self, host: str, port: int):
        self.sock = socket.create_connection((host, port), timeout=30)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.f = self.sock.makefile("rwb")

    def call(self, **cmd) -> dict:
        self.f.write(json.dumps(cmd).encode() + b"\n")
        self.f.flush()
        return json.loads(self.f.readline())


def udp_rtt(host: str, port: int, count: int, interval: float) -> dict:
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.connect((host, port))
    s.settimeout(0.2)
    rtts, lost = [], 0
    for seq in range(count):
        s.send(PKT.pack(seq, now_ns()) + b"\0" * 48)
        while True:
            try:
                data = s.recv(2048)
            except socket.timeout:
                lost += 1
                break
            rseq, sent = PKT.unpack_from(data)
            if rseq == seq:
                rtts.append((now_ns() - sent) / 1e6)
                break
        time.sleep(interval)
    return {"count": count, "lost": lost, "median_ms": r3(pct(rtts, 50)), "p95_ms": r3(pct(rtts, 95)),
            "p99_ms": r3(pct(rtts, 99)), "max_ms": r3(max(rtts) if rtts else None),
            "min_ms": r3(min(rtts) if rtts else None),
            "stdev_ms": r3(statistics.pstdev(rtts) if len(rtts) > 1 else None)}


def tcp_up(host: str, port: int, seconds: float) -> dict:
    data = socket.create_connection((host, port))
    data.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 << 20)
    buf = b"\0" * CHUNK
    df = data.makefile("rwb")
    # The server is told the byte count up front: `seconds` worth at 1 Gb/s
    # (a slower path simply takes longer; throughput is bytes / elapsed).
    total = int(seconds * 125_000_000)
    df.write(json.dumps({"op": "recv", "bytes": total}).encode() + b"\n")
    df.flush()
    t0 = time.monotonic()
    sent = 0
    while sent < total:
        n = min(CHUNK, total - sent)
        data.sendall(buf[:n])
        sent += n
    reply = json.loads(df.readline())
    elapsed = time.monotonic() - t0
    data.close()
    return {"bytes": reply["bytes"], "seconds": r3(elapsed),
            "mbit_s": r3(reply["bytes"] * 8 / elapsed / 1e6)}


def tcp_down(host: str, port: int, seconds: float) -> dict:
    data = socket.create_connection((host, port))
    data.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
    data.sendall(json.dumps({"op": "send", "seconds": seconds}).encode() + b"\n")
    total, t0, tail = 0, time.monotonic(), b""
    while True:
        b = data.recv(CHUNK)
        if not b:
            break
        total += len(b)
        tail = (tail + b)[-256:]
        if b"END{" in tail and tail.endswith(b"\n"):
            break
    elapsed = time.monotonic() - t0
    data.close()
    return {"bytes": total, "seconds": r3(elapsed), "mbit_s": r3(total * 8 / elapsed / 1e6)}


def udp_stream(ctl: Control, host: str, port: int, mbit: float, seconds: float) -> dict:
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 8 << 20)
    s.connect((host, port))
    pps = mbit * 1e6 / 8 / DGRAM
    n = int(pps * seconds)
    gap_ns = int(1e9 / pps)
    pad = b"\0" * (DGRAM - PKT.size)
    ctl.call(op="stream_begin")
    t0 = now_ns()
    for seq in range(n):
        due = t0 + seq * gap_ns
        while now_ns() < due:  # busy-wait: sleep() is too coarse at these rates
            pass
        s.send(PKT.pack(seq, now_ns()) + pad)
    sent_s = (now_ns() - t0) / 1e9
    res = ctl.call(op="stream_end", expected=n)
    res.update(target_mbit_s=mbit, sent_mbit_s=r3(n * DGRAM * 8 / sent_s / 1e6), datagram_bytes=DGRAM)
    return res


def run_client(host: str, port: int, out: str | None, streams: list[float]) -> int:
    ctl = Control(host, port)
    result = {
        "schema": "farpoint.bench.net/1",
        "started_unix": round(time.time(), 1),
        "client": platform.node(),
        "server": ctl.call(op="info"),
        "note": "Python stand-in for iperf3; see the sent_mbit_s of each stream",
    }
    steps = [("udp_rtt", lambda: udp_rtt(host, port, 1000, 0.002)),
             ("tcp_up", lambda: tcp_up(host, port, 5)),
             ("tcp_down", lambda: tcp_down(host, port, 5))]
    steps += [(f"udp_stream_{m:g}mbit", (lambda m=m: udp_stream(ctl, host, port, m, 5))) for m in streams]
    for name, fn in steps:
        print(f"{name} ...", flush=True)
        result[name] = fn()
        print("  " + json.dumps(result[name]), flush=True)
    text = json.dumps(result, indent=2) + "\n"
    if out:
        with open(out, "w") as fh:
            fh.write(text)
    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("server")
    s.add_argument("--port", type=int, default=PORT)
    s.add_argument("--lifetime", type=float, default=300.0)
    c = sub.add_parser("client")
    c.add_argument("host")
    c.add_argument("--port", type=int, default=PORT)
    c.add_argument("--out")
    c.add_argument("--stream", type=float, action="append",
                   help="paced UDP stream rate in Mb/s; repeatable (default 20, 50, 100, 200)")
    a = ap.parse_args(argv)
    if a.cmd == "server":
        return run_server(a.port, a.lifetime)
    return run_client(a.host, a.port, a.out, a.stream or [20, 50, 100, 200])


if __name__ == "__main__":
    sys.exit(main())
