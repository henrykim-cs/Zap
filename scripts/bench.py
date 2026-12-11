#!/usr/bin/env python3
"""Benchmark harness.

Starts each server configuration, drives it with load_client --json, samples
the server's peak RSS and thread count from /proc, and writes:

  results/results.json      raw numbers for every run
  results/BENCHMARKS.md     markdown tables
  web/dashboard.html        data for the dashboard's Benchmarks view (rebuild to re-embed)

Usage:  python3 scripts/bench.py [--quick] [--build build]
        python3 scripts/bench.py --inject-only    # re-embed results.json, no runs
"""
import argparse
import datetime
import json
import os
import platform
import resource
import socket
import subprocess
import sys
import time
from pathlib import Path

import dashboard_data

ROOT = Path(__file__).resolve().parent.parent


def raise_fd_limit():
    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    resource.setrlimit(resource.RLIMIT_NOFILE, (hard, hard))


def wait_port(port, timeout=5.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError(f"server on {port} did not come up")


def proc_status(pid):
    out = {}
    with open(f"/proc/{pid}/status") as f:
        for line in f:
            k, _, v = line.partition(":")
            out[k] = v.strip()
    return {
        "peak_rss_mb": int(out["VmHWM"].split()[0]) / 1024,
        "threads": int(out["Threads"]),
    }


def run(build, server_cmd, port, client_args, label):
    srv = subprocess.Popen(server_cmd, stderr=subprocess.DEVNULL, stdout=subprocess.DEVNULL)
    try:
        wait_port(port)
        cmd = [str(build / "load_client"), "--port", str(port), "--json", "--label", label] + client_args
        cli = subprocess.Popen(cmd, stdout=subprocess.PIPE, text=True)
        max_threads = 0
        while cli.poll() is None:  # sample the server while load is running
            max_threads = max(max_threads, proc_status(srv.pid)["threads"])
            time.sleep(0.2)
        res = json.loads(cli.stdout.read().strip().splitlines()[-1])
        res["server"] = proc_status(srv.pid)  # VmHWM is a high-water mark, so this is the peak
        res["server"]["threads"] = max_threads
        res["server_cmd"] = " ".join(os.path.basename(server_cmd[0]) if i == 0 else a
                                     for i, a in enumerate(server_cmd))
    finally:
        srv.terminate()
        srv.wait(timeout=30)
        time.sleep(0.5)  # let TIME_WAIT/accept queues settle between runs
    lat = res["lat_us"]
    print(f"  {label:<34} {res['connected']:>6} conns  {res['rps']:>10,.0f} req/s  "
          f"p50 {lat['p50']:>8.1f}us  p99 {lat['p99']:>8.1f}us  "
          f"rss {res['server']['peak_rss_mb']:>7.1f}MB  thr {res['server']['threads']}",
          flush=True)
    return res


def cpu_model():
    """Best-effort CPU name; /proc/cpuinfo has no model name on many ARM kernels."""
    try:
        for line in open("/proc/cpuinfo"):
            if line.lower().startswith(("model name", "hardware")):
                return line.split(":", 1)[1].strip()
    except OSError:
        pass
    return platform.processor() or "unknown"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", default=str(ROOT / "build"))
    ap.add_argument("--quick", action="store_true")
    ap.add_argument("--inject-only", action="store_true")
    ap.add_argument("--out", default=str(ROOT / "results"),
                    help="directory for results.json and BENCHMARKS.md; "
                         "the dashboard is only updated for the default directory")
    args = ap.parse_args()
    out = Path(args.out)
    default_out = out.resolve() == (ROOT / "results").resolve()
    if args.inject_only:
        R = json.loads((out / "results.json").read_text())
        write_markdown(R, out / "BENCHMARKS.md")
        dashboard_data.inject("bench-data", R)
        return 0

    build = Path(args.build)
    raise_fd_limit()
    dur = ["--duration", "3" if args.quick else "6", "--warmup", "1"]
    out.mkdir(parents=True, exist_ok=True)
    port_epoll, port_base = 9100, 9101
    epoll1 = [str(build / "tcp_server"), "--port", str(port_epoll), "--io-threads", "1"]
    baseline = [str(build / "baseline_server"), "--port", str(port_base)]
    R = {"machine": {"arch": platform.machine(), "cpu_model": cpu_model(),
                     "cpus": os.cpu_count(), "kernel": platform.release(),
                     "date": datetime.date.today().isoformat(),
                     "note": "Client and server run on the same machine over loopback"}}

    conn_counts = [10, 100, 1000, 5000, 10000]
    print("== A. connection scaling (64 B echo, 1 request in flight per connection)")
    R["scaling"] = []
    for c in conn_counts:
        common = ["--conns", str(c), "--threads", "1", "--size", "64"] + dur
        R["scaling"].append({"conns": c,
                             "epoll": run(build, epoll1, port_epoll, common, f"epoll   c={c}"),
                             "baseline": run(build, baseline, port_base, common, f"thread/conn c={c}")})

    print("== B. payload size (100 connections)")
    R["payload"] = []
    for size in [64, 512, 4096, 16384, 65536]:
        a = ["--conns", "100", "--threads", "1", "--size", str(size)] + dur
        R["payload"].append(run(build, epoll1, port_epoll, a, f"size={size}"))

    print("== C. pipelining (100 connections, 64 B)")
    R["pipeline"] = []
    for depth in [1, 4, 16, 64]:
        a = ["--conns", "100", "--threads", "1", "--size", "64", "--pipeline", str(depth)] + dur
        R["pipeline"].append(run(build, epoll1, port_epoll, a, f"pipeline={depth}"))

    print("== D. blocking backend call of 1 ms per request (200 connections)")
    R["blocking"] = []
    base_srv = [str(build / "tcp_server"), "--port", str(port_epoll), "--block-us", "1000"]
    for name, extra in [("inline, 1 I/O thread", ["--io-threads", "1"]),
                        ("inline, 2 I/O threads", ["--io-threads", "2"]),
                        ("pool, 8 workers", ["--io-threads", "1", "--workers", "8"]),
                        ("pool, 32 workers", ["--io-threads", "1", "--workers", "32"]),
                        ("pool, 128 workers", ["--io-threads", "1", "--workers", "128"])]:
        a = ["--conns", "200", "--threads", "1", "--size", "64"] + dur
        r = run(build, base_srv + extra, port_epoll, a, name)
        r["config"] = name
        R["blocking"].append(r)

    (out / "results.json").write_text(json.dumps(R, indent=2))
    write_markdown(R, out / "BENCHMARKS.md")
    if default_out:
        dashboard_data.inject("bench-data", R)
    print(f"wrote {out}/  -- open web/dashboard.html (Benchmarks tab) to explore")
    return 0


def write_markdown(R, path):
    L = [f"# Benchmark results\n",
         f"Machine: {R['machine'].get('arch', 'unknown arch')}, "
         f"{R['machine'].get('cpu_model', 'unknown CPU')}, "
         f"{R['machine']['cpus']} vCPUs, Linux {R['machine']['kernel']}. "
         f"{R['machine']['note']}, so they compete for the same cores. "
         "Closed loop: each connection sends its next request when the previous reply arrives.\n",
         "## A. Connection scaling: epoll reactor vs thread-per-connection\n",
         "| Connections | epoll req/s | epoll p50 / p99 (µs) | epoll RSS | thread/conn req/s | "
         "thread/conn p50 / p99 (µs) | thread/conn RSS | thread/conn threads |",
         "|---:|---:|---:|---:|---:|---:|---:|---:|"]
    for row in R["scaling"]:
        e, b = row["epoll"], row["baseline"]
        L.append(f"| {row['conns']:,} | {e['rps']:,.0f} | {e['lat_us']['p50']:,.0f} / {e['lat_us']['p99']:,.0f} | "
                 f"{e['server']['peak_rss_mb']:.1f} MB | {b['rps']:,.0f} | "
                 f"{b['lat_us']['p50']:,.0f} / {b['lat_us']['p99']:,.0f} | {b['server']['peak_rss_mb']:.1f} MB | "
                 f"{b['server']['threads']:,} |")
    L += ["\n## B. Payload size (100 connections, epoll, 1 I/O thread)\n",
          "| Payload | req/s | MB/s (one direction) | p50 (µs) | p99 (µs) |", "|---:|---:|---:|---:|---:|"]
    for r in R["payload"]:
        L.append(f"| {r['size']:,} B | {r['rps']:,.0f} | {r['mb_per_s']:,.1f} | {r['lat_us']['p50']:,.0f} | "
                 f"{r['lat_us']['p99']:,.0f} |")
    L += ["\n## C. Pipelining (100 connections, 64 B)\n",
          "| Requests in flight per conn | req/s | p50 (µs) | p99 (µs) |", "|---:|---:|---:|---:|"]
    for r in R["pipeline"]:
        L.append(f"| {r['pipeline']} | {r['rps']:,.0f} | {r['lat_us']['p50']:,.0f} | {r['lat_us']['p99']:,.0f} |")
    L += ["\n## D. Worker pool vs inline when each request makes a 1 ms blocking call (200 connections)\n",
          "| Server config | req/s | p50 (µs) | p99 (µs) |", "|---|---:|---:|---:|"]
    for r in R["blocking"]:
        L.append(f"| {r['config']} | {r['rps']:,.0f} | {r['lat_us']['p50']:,.0f} | {r['lat_us']['p99']:,.0f} |")
    path.write_text("\n".join(L) + "\n")


if __name__ == "__main__":
    sys.exit(main())
