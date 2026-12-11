#!/usr/bin/env python3
"""Run Zap behind emulated 5G, Wi-Fi and Bluetooth links.

For every profile in scripts/link_profiles.json this starts linksim (a userspace link
emulator) in front of tcp_server and drives it with load_client. A direct run with no
emulation is included as the reference. Writes:

  results/links.json   raw numbers (also embedded in web/dashboard.html when --out is the default)
  results/LINKS.md     tables

The emulator models delay, jitter, a shared bandwidth cap and loss; it does not model
radio behaviour. See the README section "Network profiles".

Usage:  python3 scripts/bench_links.py [--quick] [--build build] [--out DIR]
"""
import argparse
import datetime
import json
import platform
import resource
import socket
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))
import dashboard_data  # noqa: E402
SERVER_PORT, PROXY_PORT = 9000, 9100


def raise_fd_limit():
    _, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    resource.setrlimit(resource.RLIMIT_NOFILE, (hard, hard))


def wait_port(port, timeout=5.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError(f"nothing listening on port {port}")


def stop(proc):
    if proc and proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


def model_rps(p, conns, size):
    """Closed-loop prediction: conns / RTT, capped by the slower link direction."""
    by_rtt = conns / (p["rtt_ms"] / 1000.0)
    bits = 8 * (size + 4)  # payload plus the 4-byte length prefix, same size each way
    cap = min(p["up_mbit"], p["down_mbit"]) * 1e6 / bits
    return min(by_rtt, cap)


def cpu_model():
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
    ap.add_argument("--out", default=str(ROOT / "results"))
    args = ap.parse_args()
    build = Path(args.build)
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    raise_fd_limit()

    spec = json.loads((ROOT / "scripts" / "link_profiles.json").read_text())
    sizes = [64, 4096]
    duration, warmup = (2.0, 1.0) if args.quick else (5.0, 1.5)

    profiles = [{"id": "direct", "name": "Direct (no emulation)", "conns": [1, 16, 128, 512]}]
    profiles += spec["profiles"]
    if args.quick:
        for p in profiles:
            p["conns"] = [c for c in p["conns"] if c in (1, 16, 4, 7)][:2]
        sizes = [64]

    R = {"machine": {"arch": platform.machine(), "cpu_model": cpu_model(), "cpus": __import__("os").cpu_count(),
                     "kernel": platform.release(), "date": datetime.date.today().isoformat(),
                     "note": "Server, link emulator and load client share one machine over loopback"},
         "note": spec["note"], "duration_s": duration, "runs": []}

    server = subprocess.Popen([str(build / "tcp_server"), "--port", str(SERVER_PORT), "--io-threads", "2",
                               "--http-port", "0", "--stats", "0"],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        wait_port(SERVER_PORT)
        for p in profiles:
            proxy = None
            port = SERVER_PORT
            if p["id"] != "direct":
                port = PROXY_PORT
                proxy = subprocess.Popen(
                    [str(build / "linksim"), "--listen-port", str(PROXY_PORT), "--target-port", str(SERVER_PORT),
                     "--rtt-ms", str(p["rtt_ms"]), "--jitter-ms", str(p["jitter_ms"]),
                     "--loss-pct", str(p["loss_pct"]), "--up-mbit", str(p["up_mbit"]),
                     "--down-mbit", str(p["down_mbit"]), "--seed", "7"],
                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            try:
                wait_port(port)
                for size in sizes:
                    for conns in p["conns"]:
                        cmd = [str(build / "load_client"), "--port", str(port), "--conns", str(conns),
                               "--threads", "1", "--duration", str(duration), "--warmup", str(warmup),
                               "--size", str(size), "--json"]
                        r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
                        j = json.loads(r.stdout.strip().splitlines()[-1])
                        row = {"profile": p["id"], "name": p["name"], "conns": conns, "size": size,
                               "rps": j["rps"], "mb_per_s": j["mb_per_s"], "errors": j["errors"] + j["connect_failed"],
                               "p50_ms": j["lat_us"]["p50"] / 1000, "p99_ms": j["lat_us"]["p99"] / 1000,
                               "max_ms": j["lat_us"]["max"] / 1000}
                        if proxy:
                            row["model_rps"] = model_rps(p, conns, size)
                        R["runs"].append(row)
                        print(f"{p['name']:<28} {size:>5} B {conns:>4} conns {row['rps']:>10,.0f} req/s  "
                              f"p50 {row['p50_ms']:>8.2f} ms  p99 {row['p99_ms']:>8.2f} ms", flush=True)
            finally:
                stop(proxy)
                time.sleep(0.3)
    finally:
        stop(server)

    R["profiles"] = [{k: v for k, v in p.items() if k != "conns"} for p in profiles]
    (out / "links.json").write_text(json.dumps(R, indent=2) + "\n")

    m = R["machine"]
    md = ["# Network profile results", "",
          f"Machine: {m['arch']}, {m['cpu_model']}, {m['cpus']} vCPUs, Linux {m['kernel']}. "
          "Server, link emulator and load client share one machine over loopback. "
          "Closed loop, one request in flight per connection, echo workload. "
          "The link is emulated (delay, jitter, shared bandwidth, loss), not a real radio.", ""]
    for p in profiles:
        rows = [r for r in R["runs"] if r["profile"] == p["id"]]
        md.append(f"## {p['name']}")
        if p["id"] != "direct":
            md.append(f"RTT {p['rtt_ms']} ms, jitter {p['jitter_ms']} ms, loss {p['loss_pct']}%, "
                      f"up {p['up_mbit']} / down {p['down_mbit']} Mbit/s. {p['basis']}")
        md += ["", "| payload | connections | req/s | model req/s | p50 ms | p99 ms | max ms |", "|---|---|---|---|---|---|---|"]
        for r in rows:
            mod = f"{r['model_rps']:,.0f}" if "model_rps" in r else "-"
            md.append(f"| {r['size']} B | {r['conns']} | {r['rps']:,.0f} | {mod} | {r['p50_ms']:.2f} | "
                      f"{r['p99_ms']:.2f} | {r['max_ms']:.1f} |")
        md.append("")
    md += ["*model req/s* is connections / RTT, capped by the slower link direction (Little's law). "
           "Loss and jitter push measured values below it.", ""]
    (out / "LINKS.md").write_text("\n".join(md))
    if out.resolve() == (ROOT / "results").resolve():
        dashboard_data.inject("links-data", R)
    print(f"wrote {out}/links.json and LINKS.md")


if __name__ == "__main__":
    main()
