#!/usr/bin/env python3
"""Record a real /api/stats timeline for the dashboard's replay mode.

Runs tcp_server with the HTTP endpoint, drives it through a sequence of load
phases with load_client, polls /api/stats once per second, and writes the
recording to results/session.json and into web/dashboard.html. When the
dashboard can't reach a live server (opened as a file, or on GitHub Pages),
it plays this recording, clearly labeled as a replay.

Usage:  python3 scripts/record_session.py [--build build]
        python3 scripts/record_session.py --inject-only
"""
import argparse
import datetime
import json
import os
import platform
import resource
import subprocess
import sys
import threading
import time
import urllib.request
from pathlib import Path

import dashboard_data

ROOT = Path(__file__).resolve().parent.parent
PORT, HTTP_PORT = 9200, 9280

# (label, connections, pipeline depth, seconds); 0 connections = idle
PHASES = [
    ("Idle", 0, 1, 4),
    ("1,000 connections", 1000, 1, 12),
    ("5,000 connections", 5000, 1, 14),
    ("10,000 connections", 10000, 1, 18),
    ("200 connections, pipeline 16", 200, 16, 12),
    ("Idle", 0, 1, 5),
]


def fetch_stats():
    with urllib.request.urlopen(f"http://127.0.0.1:{HTTP_PORT}/api/stats", timeout=2) as r:
        return json.loads(r.read())


def compact(j, t0, phase):
    t = j["totals"]
    return {
        "t": round(j["mono_ms"] / 1000 - t0, 3), "up": round(j["uptime_s"], 2), "phase": phase,
        "active": t["active"], "messages": t["messages"], "bytes_in": t["bytes_in"], "bytes_out": t["bytes_out"],
        "accepted": t["accepted"], "closed": t["closed"], "protocol_errors": t["protocol_errors"],
        "pool_rejections": t["pool_rejections"], "read_pauses": t["read_pauses"], "accept_errors": t["accept_errors"],
        "chunks_in_use": t["chunks_in_use"], "chunk_bytes_reserved": t["chunk_bytes_reserved"],
        "worker_queue_depth": t["worker_queue_depth"], "rss_bytes": t["rss_bytes"],
        "peak_rss_bytes": t["peak_rss_bytes"], "threads": t["threads"],
        "loops": [[l["active"], l["messages"]] for l in j["loops"]],
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", default=str(ROOT / "build"))
    ap.add_argument("--io-threads", type=int, default=4)
    ap.add_argument("--inject-only", action="store_true")
    args = ap.parse_args()
    out = ROOT / "results" / "session.json"
    if args.inject_only:
        dashboard_data.inject("replay-data", json.loads(out.read_text()))
        return 0

    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    resource.setrlimit(resource.RLIMIT_NOFILE, (hard, hard))
    build = Path(args.build)
    srv = subprocess.Popen([str(build / "tcp_server"), "--port", str(PORT), "--io-threads", str(args.io_threads),
                            "--http-port", str(HTTP_PORT)], stderr=subprocess.DEVNULL)
    phase = {"i": 0}
    done = threading.Event()

    def drive():
        for i, (label, conns, depth, secs) in enumerate(PHASES):
            phase["i"] = i
            print(f"  phase {i}: {label}", flush=True)
            if conns == 0:
                time.sleep(secs)
                continue
            subprocess.run([str(build / "load_client"), "--port", str(PORT), "--conns", str(conns), "--threads", "1",
                            "--duration", str(secs), "--warmup", "0.5", "--size", "64", "--pipeline", str(depth),
                            "--json"], stdout=subprocess.DEVNULL, check=False)
        done.set()

    try:
        for _ in range(50):
            try:
                first = fetch_stats()
                break
            except OSError:
                time.sleep(0.1)
        t0 = first["mono_ms"] / 1000
        samples = [compact(first, t0, 0)]
        driver = threading.Thread(target=drive)
        driver.start()
        next_t = time.monotonic() + 1.0
        while not done.is_set():
            time.sleep(max(0.0, next_t - time.monotonic()))
            next_t += 1.0
            samples.append(compact(fetch_stats(), t0, phase["i"]))
        driver.join()
        rec = {
            "recorded_at": datetime.date.today().isoformat(),
            "machine": {"cpus": os.cpu_count(), "kernel": platform.release()},
            "listen": first["listen"], "config": first["config"],
            "phases": [p[0] for p in PHASES], "samples": samples,
        }
    finally:
        srv.terminate()
        srv.wait(timeout=30)
    out.parent.mkdir(exist_ok=True)
    out.write_text(json.dumps(rec, indent=1))
    print(f"recorded {len(samples)} samples -> {out.relative_to(ROOT)}")
    dashboard_data.inject("replay-data", rec)
    return 0


if __name__ == "__main__":
    sys.exit(main())
