#!/usr/bin/env python3
"""Chaos harness (roadmap #20): fake MT5 EA that loses REPORTS + UDP ticks.

Architecture note: the ENGINE listens for the EA (MQL5 sockets are
client-only), so the fake EA connects as a CLIENT. Ticks are injected over
UDP (mode "udp", ports 20011/20012) with a persistent ~80-point divergence
so a signal fires immediately.

Expected engine log:
  SYSTEM entries ENABLED
  WATCHDOG probe ...       (5 s REPORT deadline -> AUDIT request)
  WATCHDOG no-fill ...     (probe grace expired -> gate cleared)

Usage: python tools/chaos_test.py --engine build/hft_mvp --config config/chaos_replay.json
"""
import argparse
import os
import shutil
import socket
import subprocess
import sys
import threading
import time

EA_PORT = 21999
FAST_UDP = 20011
SLOW_UDP = 20012


def fake_ea_client(stop_evt: threading.Event) -> None:
    deadline = time.time() + 6.0
    conn = None
    while time.time() < deadline and not stop_evt.is_set():
        try:
            conn = socket.create_connection(("127.0.0.1", EA_PORT), timeout=0.5)
            break
        except OSError:
            time.sleep(0.1)
    if conn is None:
        return
    conn.settimeout(0.2)
    buf = b""
    n_order = 0
    try:
        while not stop_evt.is_set():
            try:
                chunk = conn.recv(4096)
            except socket.timeout:
                continue
            if not chunk:
                break
            buf += chunk
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                text = line.decode("ascii", "replace").strip("\r")
                if text.startswith("ORDER|"):
                    parts = text.split("|")
                    oid = parts[1] if len(parts) > 1 else "0"
                    n_order += 1
                    if n_order == 1:
                        continue  # chaos: lost REPORT
                    conn.sendall(
                        f"REPORT|{oid}|FILLED|0.01|1.08500|{900000 + n_order}\n".encode())
                elif text.startswith("AUDIT|"):
                    sym = text.split("|", 1)[1] if "|" in text else "EURUSD"
                    conn.sendall(f"AUDITEND|{sym}|0|0.00\n".encode())
    finally:
        conn.close()


def tick_sender(stop_evt: threading.Event, seconds: float) -> None:
    fs = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    ss = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    end = time.time() + seconds
    fast = b"35=W55=EURUSD132=1.08500133=1.08502134=10135=10"
    slow = b"35=W55=EURUSD132=1.08420133=1.08424134=10135=10"
    while time.time() < end and not stop_evt.is_set():
        fs.sendto(fast, ("127.0.0.1", FAST_UDP))
        ss.sendto(slow, ("127.0.0.1", SLOW_UDP))
        time.sleep(0.04)
    fs.close()
    ss.close()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--engine", default="build/hft_mvp")
    ap.add_argument("--config", default="config/chaos_replay.json")
    ap.add_argument("--timeout", type=float, default=30.0)
    a = ap.parse_args()
    if os.name == "nt" and not a.engine.lower().endswith(".exe"):
        a.engine += ".exe"

    os.makedirs("logs", exist_ok=True)
    log_path = os.path.join("logs", "chaos_engine.log")
    journal = os.path.join("state", "positions.journal")
    bak = journal + ".chaos_bak"
    if os.path.exists(journal):
        shutil.move(journal, bak)

    stop_evt = threading.Event()
    ea_thread = threading.Thread(target=fake_ea_client, args=(stop_evt,), daemon=True)
    ea_thread.start()

    with open(log_path, "wb") as log:
        proc = subprocess.Popen([a.engine, a.config], stdout=log, stderr=log)
    ticks_end = time.time() + 13.0
    t_sender = threading.Thread(target=tick_sender,
                                args=(stop_evt, ticks_end - time.time()),
                                daemon=True)
    t_sender.start()

    deadline = time.time() + a.timeout
    while proc.poll() is None and time.time() < deadline:
        time.sleep(0.2)
    if proc.poll() is None:
        proc.kill()
        proc.wait()
        print("chaos: engine did not exit in time")
        ok = False
    else:
        ok = True
    stop_evt.set()
    ea_thread.join(timeout=2)
    t_sender.join(timeout=2)

    text = open(log_path, "r", encoding="utf-8", errors="replace").read()
    checks = {
        "entries": "entries ENABLED" in text,
        "probe": "WATCHDOG probe" in text,
        "no_fill": "WATCHDOG no-fill" in text,
    }
    for name, passed in checks.items():
        print(f"chaos check {name}: {'PASS' if passed else 'FAIL'}")
    if os.path.exists(bak):
        if os.path.exists(journal):
            os.remove(journal)
        shutil.move(bak, journal)
    elif os.path.exists(journal):
        os.remove(journal)
    passed = ok and all(checks.values())
    print("CHAOS TEST", "PASSED" if passed else "FAILED")
    return 0 if passed else 1


if __name__ == "__main__":
    sys.exit(main())