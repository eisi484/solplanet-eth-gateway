#!/usr/bin/env python3
"""
Modbus-TCP stress test simulating evcc + a parallel second client:
- Primary client: holds ONE persistent TCP connection and every `interval` seconds
  sends two back-to-back FC 0x04 requests: (addr=1370, count=2) and (addr=1304, count=2).
- Secondary client: parallel persistent TCP connection polling (addr=1302, count=2)
  every `interval` seconds.
- Default duration: 600 s (10 minutes), interval: 2.0 s.
"""

import argparse
import socket
import struct
import sys
import threading
import time


def mbap_read_fc04(sock: socket.socket, tx_id: int, unit: int, addr: int, count: int) -> bytes:
    req = struct.pack(">HHHBBHH", tx_id & 0xFFFF, 0, 6, unit, 4, addr, count)
    sock.sendall(req)

    hdr = b""
    while len(hdr) < 7:
        chunk = sock.recv(7 - len(hdr))
        if not chunk:
            raise ConnectionError("EOF while reading MBAP header")
        hdr += chunk

    rx_tx, proto, length, rx_unit = struct.unpack(">HHHB", hdr)
    if rx_tx != (tx_id & 0xFFFF) or proto != 0 or length < 2:
        raise ValueError(f"Invalid MBAP header: tx={rx_tx} proto={proto} len={length}")

    rem = length - 1
    pdu = b""
    while len(pdu) < rem:
        chunk = sock.recv(rem - len(pdu))
        if not chunk:
            raise ConnectionError("EOF while reading PDU")
        pdu += chunk

    if pdu[0] & 0x80:
        raise RuntimeError(f"Modbus Exception 0x{pdu[1]:02X} for addr={addr}")
    if pdu[0] != 4 or pdu[1] != count * 2:
        raise ValueError(f"Unexpected PDU: fc=0x{pdu[0]:02X} bytes={pdu[1]}")
    return pdu[2:]


def worker(name: str, host: str, port: int, unit: int, queries: list,
           duration_s: float, interval_s: float, results: dict) -> None:
    ok_cnt = 0
    err_cnt = 0
    exc_0b_cnt = 0
    tx_id = 1
    deadline = time.monotonic() + duration_s

    sock = None
    try:
        sock = socket.create_connection((host, port), timeout=5.0)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        while time.monotonic() < deadline:
            t0 = time.monotonic()
            for addr, count, signed in queries:
                try:
                    data = mbap_read_fc04(sock, tx_id, unit, addr, count)
                    tx_id += 1
                    ok_cnt += 1
                    _ = struct.unpack(">i" if signed else ">I", data)[0]
                except RuntimeError as e:
                    err_cnt += 1
                    if "0x0B" in str(e):
                        exc_0b_cnt += 1
                    print(f"[{name}] {e}", flush=True)
                except Exception as e:
                    err_cnt += 1
                    print(f"[{name}] Error ({e}), reconnecting...", flush=True)
                    try:
                        sock.close()
                    except Exception:
                        pass
                    time.sleep(0.5)
                    sock = socket.create_connection((host, port), timeout=5.0)
                    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

            elapsed = time.monotonic() - t0
            sleep_s = interval_s - elapsed
            if sleep_s > 0:
                time.sleep(min(sleep_s, max(0.0, deadline - time.monotonic())))
    finally:
        if sock:
            try:
                sock.close()
            except Exception:
                pass
        results[name] = {"ok": ok_cnt, "errors": err_cnt, "exc_0b": exc_0b_cnt}


def main() -> int:
    ap = argparse.ArgumentParser(description="evcc-style Modbus-TCP stress test")
    ap.add_argument("--host", required=True, help="Target gateway IP or hostname")
    ap.add_argument("--port", type=int, default=502)
    ap.add_argument("--unit", type=int, default=3)
    ap.add_argument("--duration", type=float, default=600.0, help="Duration in seconds (default 600)")
    ap.add_argument("--interval", type=float, default=2.0, help="Cycle interval in seconds (default 2.0)")
    args = ap.parse_args()

    results = {}
    t1 = threading.Thread(
        target=worker,
        args=("evcc-primary", args.host, args.port, args.unit,
              [(1370, 2, True), (1304, 2, False)],
              args.duration, args.interval, results),
    )
    t2 = threading.Thread(
        target=worker,
        args=("parallel-client", args.host, args.port, args.unit,
              [(1302, 2, False)],
              args.duration, args.interval, results),
    )

    print(f"Starting Modbus-TCP stress test against {args.host}:{args.port} "
          f"unit={args.unit} duration={args.duration}s interval={args.interval}s")
    t1.start()
    t2.start()
    t1.join()
    t2.join()

    print("Results:", results)
    total_err = sum(r["errors"] for r in results.values())
    return 0 if total_err == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
