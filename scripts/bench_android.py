#!/usr/bin/env python3
"""Benchmark Zap on an Android phone over adb.

Pushes an Android build (scripts/android_build.sh) to the phone, runs the unit tests
there, reads the CPU clusters from sysfs, then measures:

  1. One core of each cluster. The server is pinned to a single core and the load
     client to two cores outside that cluster, at full load. Reports requests/s,
     latency, requests per CPU-second, the core's average clock, and approximate CPU
     cycles per request (CPU time x average clock / requests).
  2. The same cores at fixed request rates, to compare CPU use and latency when no
     core is saturated.
  3. 1,000 connections with the server on the fastest half of the cores.

Runs are interleaved across clusters, repeated (the median is kept) and separated by
a cool-down, and the battery temperature is logged so thermal throttling is visible.

Writes results/android.json and results/ANDROID.md and, unless --no-dashboard is
given or --out is elsewhere, embeds the data in web/dashboard.html.

  python3 scripts/bench_android.py
  python3 scripts/bench_android.py --build build-android --serial R5CX10ABCDE
  python3 scripts/bench_android.py --quick

Needs adb (Android platform tools) and a phone with USB debugging enabled. Nothing is
installed on the phone: the binaries go to a "zap" folder in /data/local/tmp, which
--cleanup removes afterwards.
"""
import argparse
import datetime
import json
import math
import posixpath
import shutil
import statistics
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))
import dashboard_data  # noqa: E402

DEVICE_DIR = posixpath.join("/data/local/tmp", "zap")
RUN_ONE = ROOT / "scripts" / "android" / "run_one.sh"
BINARIES = ["tcp_server", "load_client", "tests"]
PORT = 9311
ELF_MACHINE = {"arm64-v8a": 183, "x86_64": 62}

# SoC model numbers reported by ro.soc.model, for labels only. Unknown ones show the
# model number alone.
SOC_NAMES = {
    "SM8850": "Snapdragon 8 Elite Gen 5",
    "SM8750": "Snapdragon 8 Elite",
    "SM8650": "Snapdragon 8 Gen 3",
    "SM8635": "Snapdragon 8s Gen 3",
    "SM8550": "Snapdragon 8 Gen 2",
    "SM8475": "Snapdragon 8+ Gen 1",
    "SM8450": "Snapdragon 8 Gen 1",
    "SM8350": "Snapdragon 888",
    "SM8250": "Snapdragon 865",
    "SM8150": "Snapdragon 855",
    "SM7675": "Snapdragon 7+ Gen 3",
    "SM7550": "Snapdragon 7 Gen 3",
}


class Adb:
    def __init__(self, exe, serial, port=None):
        self.base = [exe] + (["-P", str(port)] if port else []) + (["-s", serial] if serial else [])

    def run(self, *args, timeout=120, check=True):
        r = subprocess.run(self.base + [str(a) for a in args], capture_output=True, text=True, timeout=timeout)
        if check and r.returncode != 0:
            msg = (r.stderr or r.stdout).strip()
            raise RuntimeError(f"adb {' '.join(str(a) for a in args)} failed ({r.returncode}): {msg}")
        return r

    def shell(self, cmd, timeout=120, check=True):
        return self.run("shell", cmd, timeout=timeout, check=check).stdout.replace("\r\n", "\n")

    def prop(self, name):
        return self.shell(f"getprop {name}", check=False).strip()


def fail(msg):
    print(f"error: {msg}", file=sys.stderr)
    sys.exit(1)


def pick_device(exe, serial, port=None):
    cmd = [exe] + (["-P", str(port)] if port else []) + ["devices"]
    out = subprocess.run(cmd, capture_output=True, text=True, timeout=30).stdout
    rows = [line.split("\t") for line in out.splitlines()[1:] if "\t" in line]
    ready = [s for s, state in rows if state.strip() == "device"]
    if serial:
        if serial not in ready:
            fail(f"device {serial} is not connected and authorized (adb devices lists: {rows or 'nothing'})")
        return serial
    if not ready:
        hint = ""
        if any(state.strip() == "unauthorized" for _, state in rows):
            hint = " One device is unauthorized: unlock it and accept the USB debugging prompt."
        fail("no Android device found. Connect a phone with USB debugging enabled, or start a remote "
             "session (see the README: Qualcomm Device Cloud), then check with: adb devices" + hint)
    if len(ready) > 1:
        fail(f"several devices are connected ({', '.join(ready)}); choose one with --serial")
    return ready[0]


def elf_machine(path):
    with open(path, "rb") as f:
        head = f.read(20)
    if head[:4] != b"\x7fELF":
        return None
    return int.from_bytes(head[18:20], "little")


def check_build(build, abi):
    missing = [b for b in BINARIES if not (build / b).is_file()]
    if missing:
        fail(f"{build} is missing {', '.join(missing)}. Build it first: scripts/android_build.sh --out {build}")
    machine = elf_machine(build / "tcp_server")
    if machine != ELF_MACHINE.get(abi):
        fail(f"the binaries in {build} are not built for this phone's ABI ({abi}). "
             f"Run scripts/android_build.sh --abi {abi}")
    if b"/system/bin/linker" not in (build / "tcp_server").read_bytes():
        print("warning: tcp_server does not look like an NDK build and may not run on Android", file=sys.stderr)


def device_info(adb):
    soc_model = adb.prop("ro.soc.model")
    info = {
        "manufacturer": adb.prop("ro.product.manufacturer"),
        "model": adb.prop("ro.product.model"),
        "soc_manufacturer": adb.prop("ro.soc.manufacturer"),
        "soc_model": soc_model,
        "soc_name": SOC_NAMES.get(soc_model[:6], ""),
        "platform": adb.prop("ro.board.platform"),
        "android": adb.prop("ro.build.version.release"),
        "sdk": adb.prop("ro.build.version.sdk"),
        "abi": adb.prop("ro.product.cpu.abi"),
        "kernel": adb.shell("uname -r", check=False).strip(),
    }
    info["snapdragon"] = info["soc_manufacturer"].upper() in ("QTI", "QUALCOMM") or soc_model.startswith("SM")
    return info


TOPOLOGY_CMD = (
    'for c in /sys/devices/system/cpu/cpu[0-9]*; do '
    'printf "%s|%s|%s|%s|%s\\n" "${c##*cpu}" "$(cat $c/online 2>/dev/null)" "$(cat $c/cpu_capacity 2>/dev/null)" '
    '"$(cat $c/cpufreq/cpuinfo_max_freq 2>/dev/null)" "$(cat $c/cpufreq/related_cpus 2>/dev/null)"; done; '
    'echo "allowed|$(grep Cpus_allowed_list /proc/self/status)"; '
    'echo "cpuset|$(cat /proc/self/cpuset 2>/dev/null)"'
)


def parse_cpu_list(text):
    cpus = set()
    for part in text.replace(" ", "").split(","):
        if not part:
            continue
        lo, _, hi = part.partition("-")
        cpus.update(range(int(lo), int(hi or lo) + 1))
    return sorted(cpus)


def fmt_cpus(cpus):
    cpus = sorted(set(cpus))
    out, i = [], 0
    while i < len(cpus):
        j = i
        while j + 1 < len(cpus) and cpus[j + 1] == cpus[j] + 1:
            j += 1
        out.append(str(cpus[i]) if i == j else f"{cpus[i]}-{cpus[j]}")
        i = j + 1
    return ",".join(out)


def topology(adb):
    """CPU clusters (frequency domains) the shell may use, slowest first."""
    cpus, allowed, cpuset = {}, None, ""
    for line in adb.shell(TOPOLOGY_CMD).splitlines():
        parts = line.split("|")
        if parts[0] == "allowed":
            text = parts[1].split(":", 1)[-1].strip()
            allowed = set(parse_cpu_list(text)) if text else None
        elif parts[0] == "cpuset":
            cpuset = parts[1].strip()
        elif len(parts) == 5 and parts[0].isdigit():
            n, online, cap, maxf, related = parts
            cpus[int(n)] = {
                "online": online.strip() != "0",
                "capacity": int(cap) if cap.strip().isdigit() and int(cap) > 0 else None,
                "max_mhz": int(maxf) / 1000 if maxf.strip().isdigit() and int(maxf) > 0 else None,
                "related": tuple(sorted(int(x) for x in related.split())) if related.strip() else None,
            }
    usable = {n: c for n, c in cpus.items() if c["online"] and (allowed is None or n in allowed)}
    if not usable:
        fail("could not read the CPU topology from /sys/devices/system/cpu")

    # A cluster here is a set of cores with the same top clock and capacity. Separate
    # frequency domains (cpufreq policies) of identical cores are merged, and cores that
    # report no speed at all (emulators, some VMs) form a single group.
    groups = {}
    for n, c in usable.items():
        key = ("speed", c["max_mhz"], c["capacity"]) if (c["max_mhz"] or c["capacity"]) else ("all",)
        groups.setdefault(key, []).append(n)

    clusters = []
    for members in groups.values():
        members.sort()
        caps = [usable[n]["capacity"] for n in members if usable[n]["capacity"] is not None]
        freqs = [usable[n]["max_mhz"] for n in members if usable[n]["max_mhz"]]
        clusters.append({"cpus": members, "capacity": max(caps) if caps else None,
                         "max_mhz": max(freqs) if freqs else None})
    clusters.sort(key=lambda c: (c["capacity"] or 0, c["max_mhz"] or 0, c["cpus"][0]))
    for i, c in enumerate(clusters):
        c["id"] = i
        if c["max_mhz"]:
            c["label"] = f"{len(c['cpus'])} × {c['max_mhz'] / 1000:.2f} GHz"
        else:
            c["label"] = plural(len(c["cpus"]), "core")
        c["server_cpu"] = c["cpus"][-1]  # avoid CPU 0, which takes many interrupts on Android
    return clusters, usable, (fmt_cpus(allowed) if allowed else ""), cpuset


def speed_rank(usable):
    """CPUs ordered fastest first."""
    return sorted(usable, key=lambda n: (-(usable[n]["capacity"] or 0), -(usable[n]["max_mhz"] or 0), -n))


def client_cpus_for(cluster, usable, count=2):
    """The fastest CPUs outside the server's cluster, so the client is not the limit."""
    outside = [n for n in speed_rank(usable) if n not in cluster["cpus"]]
    inside = [n for n in speed_rank(usable) if n in cluster["cpus"] and n != cluster["server_cpu"]]
    picked = (outside + inside)[:count]
    return picked or [cluster["server_cpu"]]


def battery_temp(adb):
    for line in adb.shell("dumpsys battery", check=False).splitlines():
        line = line.strip()
        if line.startswith("temperature:"):
            try:
                return int(line.split(":")[1]) / 10
            except ValueError:
                return None
    return None


def run_one(adb, s, server_cpus, client_cpus, conns, rate):
    args = [PORT, fmt_cpus(server_cpus), len(server_cpus), fmt_cpus(client_cpus), len(client_cpus), conns,
            s.duration, s.warmup, rate, s.size]
    cmd = "sh " + posixpath.join(DEVICE_DIR, "run_one.sh") + " " + " ".join(str(a) for a in args)
    before = battery_temp(adb)
    r = adb.run("shell", cmd, timeout=s.duration + s.warmup + 180, check=False)
    after = battery_temp(adb)
    notes = [line for line in r.stderr.splitlines() if line.strip()]
    lines = [line for line in r.stdout.splitlines() if line.startswith("{")]
    if r.returncode != 0 or not lines:
        raise RuntimeError("run failed on the phone:\n" + "\n".join(notes + r.stdout.splitlines()[-5:]))
    j = json.loads(lines[-1])
    srv = j.get("server") or {}
    mhz = (j.get("mhz") or {}).get("mean")
    m = {
        "rps": j["rps"],
        "p50_ms": j["lat_us"]["p50"] / 1000,
        "p99_ms": j["lat_us"]["p99"] / 1000,
        "errors": j["errors"] + j["connect_failed"] + j["bad"],
        "server_util": srv.get("cpu_util"),
        "req_per_cpu_s": srv.get("req_per_cpu_s"),
        "peak_rss_mb": srv["peak_rss_kb"] / 1024 if srv.get("peak_rss_kb") else None,
        "threads": srv.get("threads"),
        "client_util": j["client_cpu_s"] / s.duration if j.get("client_cpu_s") is not None else None,
        "mhz": mhz,
        "cycles_per_req": (srv["cpu_s"] * mhz * 1e6 / j["requests"])
        if (mhz and srv.get("cpu_s") and j["requests"]) else None,
        "temp_c": after if after is not None else before,
    }
    return m, [n for n in notes if n.startswith("note:")]


def median_of(runs):
    out = {}
    for key in runs[0]:
        vals = [r[key] for r in runs if r.get(key) is not None]
        out[key] = statistics.median(vals) if vals else None
    out["runs"] = len(runs)
    return out


def round_sig(x, digits=2):
    if x <= 0:
        return 0
    p = 10 ** (math.floor(math.log10(x)) - digits + 1)
    return int(max(p, math.floor(x / p) * p))


def fmt_num(v, digits=0):
    return "-" if v is None else f"{v:,.{digits}f}"


def plural(n, word):
    return f"{n} {word}" + ("" if n == 1 else "s")


def cpu_word(cpus):
    return ("CPU " if len(cpus) == 1 else "CPUs ") + fmt_cpus(cpus)


def write_markdown(R, path):
    d = R["device"]
    soc = d["soc_model"] + (f" ({d['soc_name']})" if d["soc_name"] else "")
    md = ["# Zap on an Android phone", "",
          f"{d['manufacturer']} {d['model']}, {soc or d['platform']}, Android {d['android']} (API {d['sdk']}), "
          f"kernel {d['kernel']}. Measured {R['date']}; shell CPUs {R['cpus_allowed'] or 'all'}"
          f"{', cpuset ' + R['cpuset'] if R['cpuset'] else ''}.", "",
          f"Server and load client both run on the phone over loopback, pinned to different cores. "
          f"Echo of {R['settings']['size']} B, {R['settings']['conns']} connections, "
          f"{R['settings']['duration']} s per run after {R['settings']['warmup']} s warm-up, median of "
          f"{R['settings']['repeat']} interleaved runs with {R['settings']['cooldown']} s cool-downs. "
          f"Battery temperature {fmt_num(R['temps']['min'], 1)} to {fmt_num(R['temps']['max'], 1)} °C.", "",
          "## One core of each cluster, full load", "",
          "| Cluster | Server core | Client cores | req/s | p50 ms | p99 ms | Server CPU | req per CPU-s | Avg clock MHz | Cycles per request |",
          "|---|---|---|---|---|---|---|---|---|---|"]
    for r in R["single_core"]:
        flag = " (client-bound)" if r["client_bound"] else ""
        md.append(f"| {r['label']} | {r['server_cpu']} | {fmt_cpus(r['client_cpus'])} | {fmt_num(r['rps'])}{flag} | "
                  f"{fmt_num(r['p50_ms'], 2)} | {fmt_num(r['p99_ms'], 2)} | "
                  f"{fmt_num(r['server_util'] * 100 if r['server_util'] is not None else None)}% | "
                  f"{fmt_num(r['req_per_cpu_s'])} | {fmt_num(r['mhz'])} | {fmt_num(r['cycles_per_req'])} |")
    md += ["", "*Cycles per request* is server CPU time x average clock of its core / requests: an estimate "
           "that folds in kernel time for both directions of loopback traffic. Lower is better.", "",
           "## Fixed load", "",
           "| Rate req/s | Cluster | Achieved req/s | p50 ms | p99 ms | Server CPU | req per CPU-s | Avg clock MHz |",
           "|---|---|---|---|---|---|---|---|"]
    for r in R["fixed_rate"]:
        md.append(f"| {fmt_num(r['rate'])} | {r['label']} | {fmt_num(r['rps'])} | {fmt_num(r['p50_ms'], 2)} | "
                  f"{fmt_num(r['p99_ms'], 2)} | "
                  f"{fmt_num(r['server_util'] * 100 if r['server_util'] is not None else None, 1)}% | "
                  f"{fmt_num(r['req_per_cpu_s'])} | {fmt_num(r['mhz'])} |")
    sc = R.get("scale")
    if sc:
        md += ["", f"## {sc['conns']:,} connections", "",
               f"Server on {cpu_word(sc['server_cpus'])} ({plural(len(sc['server_cpus']), 'event loop')}), "
               f"client on {cpu_word(sc['client_cpus'])}: {fmt_num(sc['rps'])} req/s, "
               f"p99 {fmt_num(sc['p99_ms'], 2)} ms, server peak memory {fmt_num(sc['peak_rss_mb'], 1)} MB, "
               f"{fmt_num(sc['threads'])} threads, {fmt_num(sc['errors'])} errors."]
    if R["notes"]:
        md += ["", "## Notes", ""] + [f"- {n}" for n in R["notes"]]
    path.write_text("\n".join(md) + "\n")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--build", default=None, help="Android build directory (default build-android, or "
                                                  "build-android-x86_64 for an x86_64 emulator)")
    ap.add_argument("--serial", help="device serial when several are connected (see adb devices)")
    ap.add_argument("--adb", default=shutil.which("adb") or "adb")
    ap.add_argument("--adb-port", type=int, help="adb server port, for a tunnel to a remote device "
                                                  "(the port in Qualcomm Device Cloud's Connect dialog)")
    ap.add_argument("--quick", action="store_true", help="short smoke run (about a minute)")
    ap.add_argument("--duration", type=float)
    ap.add_argument("--warmup", type=float)
    ap.add_argument("--repeat", type=int)
    ap.add_argument("--cooldown", type=float, help="seconds between runs, so the phone cools down")
    ap.add_argument("--conns", type=int)
    ap.add_argument("--size", type=int, default=64)
    ap.add_argument("--out", default=str(ROOT / "results"))
    ap.add_argument("--no-dashboard", action="store_true", help="do not embed the results in web/dashboard.html")
    ap.add_argument("--cleanup", action="store_true", help="delete the pushed files from the phone afterwards")
    s = ap.parse_args()
    quick = s.quick
    s.duration = s.duration or (2.0 if quick else 5.0)
    s.warmup = s.warmup if s.warmup is not None else (0.5 if quick else 1.5)
    s.repeat = s.repeat or (1 if quick else 3)
    s.cooldown = s.cooldown if s.cooldown is not None else (1.0 if quick else 6.0)
    s.conns = s.conns or (32 if quick else 64)
    scale_conns = 200 if quick else 1000

    if not shutil.which(s.adb) and not Path(s.adb).is_file():
        fail("adb not found. Install the Android platform tools (macOS: brew install --cask android-platform-tools)")
    adb = Adb(s.adb, pick_device(s.adb, s.serial, s.adb_port), s.adb_port)
    dev = device_info(adb)
    if dev["abi"] not in ELF_MACHINE:
        fail(f"unsupported ABI {dev['abi']!r}; Zap is built for arm64-v8a phones and x86_64 emulators")
    build = Path(s.build) if s.build else ROOT / ("build-android" if dev["abi"] == "arm64-v8a"
                                                 else f"build-android-{dev['abi']}")
    check_build(build, dev["abi"])
    soc = dev["soc_model"] + (f" ({dev['soc_name']})" if dev["soc_name"] else "")
    print(f"device: {dev['manufacturer']} {dev['model']}, {soc or dev['platform'] or 'unknown SoC'}, "
          f"Android {dev['android']}, {dev['abi']}")

    notes = []
    if "Awake" not in adb.shell("dumpsys power | grep mWakefulness", check=False):
        print("warning: the screen seems to be off. Keep it on (Developer options > Stay awake) so the "
              "phone does not suspend during a run.", file=sys.stderr)
    if adb.shell("settings get global low_power", check=False).strip() == "1":
        notes.append("Battery saver was on, which caps CPU clocks.")
        print("warning: battery saver is on and caps CPU clocks; turn it off for representative numbers",
              file=sys.stderr)

    adb.shell(f"mkdir -p {DEVICE_DIR}")
    for name in BINARIES:
        adb.run("push", build / name, posixpath.join(DEVICE_DIR, name), timeout=300)
    adb.run("push", RUN_ONE, posixpath.join(DEVICE_DIR, "run_one.sh"))
    adb.shell(f"chmod 755 {' '.join(posixpath.join(DEVICE_DIR, n) for n in BINARIES + ['run_one.sh'])}")

    print("running the unit tests on the phone ...", flush=True)
    t = adb.run("shell", f"cd {DEVICE_DIR} && ./tests", timeout=300, check=False)
    if t.returncode != 0:
        print(t.stdout[-3000:], t.stderr[-3000:], sep="\n", file=sys.stderr)
        fail("unit tests failed on the phone; not benchmarking")
    print("  " + ((t.stderr or t.stdout).strip().splitlines() or ["passed"])[-1])

    clusters, usable, allowed, cpuset = topology(adb)
    for c in clusters:
        cap = f", capacity {c['capacity']}" if c["capacity"] else ""
        print(f"cluster {c['id']}: CPUs {fmt_cpus(c['cpus'])} ({c['label']}{cap}); server core {c['server_cpu']}")
    if len(clusters) == 1:
        notes.append("All usable CPUs report the same speed (no cpufreq clusters), so only one cluster is compared.")

    per_run = s.duration + s.warmup + 2 + s.cooldown
    n_runs = len(clusters) * s.repeat * (2 if quick else 3) + 1
    print(f"about {n_runs} runs, roughly {max(1, round(n_runs * per_run / 60))} min. "
          "Keep the phone still, plugged in and with the screen on.", flush=True)

    temps = []

    def measure(cluster, client, conns, rate):
        m, run_notes = run_one(adb, s, [cluster["server_cpu"]], client, conns, rate)
        for n in run_notes:
            if n not in notes:
                notes.append(n)
        if m["temp_c"] is not None:
            temps.append(m["temp_c"])
        time.sleep(s.cooldown)
        return m

    def report(tag, c, m):
        util = f"{m['server_util'] * 100:.0f}%" if m["server_util"] is not None else "?"
        clock = f"{m['mhz']:.0f} MHz" if m["mhz"] else "clock n/a"
        temp = f"{m['temp_c']:.1f} °C" if m["temp_c"] is not None else ""
        print(f"  {tag:<10} cluster {c['id']} ({c['label']:<14}) {m['rps']:>10,.0f} req/s  "
              f"p99 {m['p99_ms']:6.2f} ms  server CPU {util:>5}  {clock:>10}  {temp}", flush=True)

    # 1. full load, one core per cluster; interleaved so heat affects every cluster alike
    print("one core of each cluster, full load:")
    raw = {c["id"]: [] for c in clusters}
    for rep in range(s.repeat):
        for c in clusters:
            m = measure(c, client_cpus_for(c, usable), s.conns, 0)
            raw[c["id"]].append(m)
            report(f"run {rep + 1}", c, m)
    single = []
    for c in clusters:
        med = median_of(raw[c["id"]])
        med.update({"cluster": c["id"], "label": c["label"], "cpus": c["cpus"], "server_cpu": c["server_cpu"],
                    "client_cpus": client_cpus_for(c, usable), "max_mhz": c["max_mhz"], "capacity": c["capacity"],
                    "client_bound": med["server_util"] is not None and med["server_util"] < 0.85})
        single.append(med)
    if any(r["client_bound"] for r in single):
        notes.append("Where marked client-bound, the server core was below 85% busy at full load, so the load "
                     "client (not the server) set the limit and that cluster's maximum is understated.")

    # 2. fixed rates, relative to the slowest core's maximum so every cluster can keep up
    slowest = min(r["rps"] for r in single)
    rates = [round_sig(slowest * 0.5)] if quick else [round_sig(slowest * 0.1), round_sig(slowest * 0.5)]
    print(f"fixed load at {', '.join(f'{r:,}' for r in rates)} req/s:")
    fixed = []
    for rate in rates:
        raw = {c["id"]: [] for c in clusters}
        for rep in range(s.repeat):
            for c in clusters:
                m = measure(c, client_cpus_for(c, usable), s.conns, rate)
                raw[c["id"]].append(m)
                report(f"{rate:,}/s", c, m)
        for c in clusters:
            med = median_of(raw[c["id"]])
            med.update({"rate": rate, "cluster": c["id"], "label": c["label"], "server_cpu": c["server_cpu"]})
            fixed.append(med)

    # 3. many connections, server on the fastest half of the cores
    ranked = speed_rank(usable)
    n_server = max(1, min(4, len(ranked) // 2))
    server_cpus = sorted(ranked[:n_server])
    client = sorted(ranked[n_server:n_server + 4]) or server_cpus
    print(f"{scale_conns:,} connections, server on {cpu_word(server_cpus)}, client on {cpu_word(client)}:")
    m, run_notes = run_one(adb, s, server_cpus, client, scale_conns, 0)
    if m["temp_c"] is not None:
        temps.append(m["temp_c"])
    print(f"  {m['rps']:,.0f} req/s  p99 {m['p99_ms']:.2f} ms  peak memory {m['peak_rss_mb'] or 0:.1f} MB  "
          f"{m['errors']} errors", flush=True)
    scale = dict(m, conns=scale_conns, server_cpus=server_cpus, client_cpus=client)

    if temps and max(temps) - min(temps) > 5:
        notes.append(f"The battery warmed by {max(temps) - min(temps):.1f} °C during the runs; later runs may "
                     "have been throttled. Interleaving spreads that across clusters.")

    R = {
        "device": dev,
        "date": datetime.date.today().isoformat(),
        "cpus_allowed": allowed,
        "cpuset": cpuset,
        "settings": {"duration": s.duration, "warmup": s.warmup, "repeat": s.repeat, "cooldown": s.cooldown,
                     "conns": s.conns, "size": s.size, "quick": quick},
        "clusters": clusters,
        "single_core": single,
        "fixed_rate": fixed,
        "scale": scale,
        "temps": {"min": min(temps) if temps else None, "max": max(temps) if temps else None},
        "notes": notes,
    }
    out = Path(s.out)
    out.mkdir(parents=True, exist_ok=True)
    (out / "android.json").write_text(json.dumps(R, indent=2) + "\n")
    write_markdown(R, out / "ANDROID.md")
    if not s.no_dashboard and out.resolve() == (ROOT / "results").resolve():
        dashboard_data.inject("android-data", R)
    if s.cleanup:
        adb.shell(f"rm -r {DEVICE_DIR}", check=False)
    print(f"wrote {out / 'android.json'} and {out / 'ANDROID.md'}")


if __name__ == "__main__":
    main()
