# High-Performance Multithreaded TCP Server (C++20, epoll and kqueue)

A from-scratch TCP server built on non-blocking sockets and edge-triggered `epoll` (`kqueue` on
macOS and iOS), with a
"one event loop per thread" reactor, a bounded worker thread pool, a slab allocator for socket
buffers, a load generator that drives 10,000 concurrent connections, a benchmark harness that
compares it against a classic thread-per-connection server, and a **live metrics dashboard
served by the binary itself**.

![Live dashboard replaying a 10,000-connection session](docs/dashboard-live.png)

**Headline result (10,000 concurrent connections, 2 vCPUs shared by client and server):**

| | epoll reactor | thread-per-connection |
|---|---:|---:|
| Throughput | **163,373 req/s** | 60,528 req/s |
| p99 latency | **81.8 ms** | 201.3 ms |
| Server peak memory (RSS) | **5.5 MB** | 130.2 MB |
| Server threads | **2** | 10,001 |

That's 2.7× the throughput at 2.5× lower tail latency, in 24× less memory. The reactor's memory
barely moves between 10 and 10,000 connections (4.0 → 5.5 MB).

## Limits

What these numbers do and do not show:

- **It is an echo server with a minimal protocol** (length-prefixed frames, no TLS, no
  authentication). Real request handling, encryption and parsing would cost more per request.
- **The headline numbers come from loopback on 2 vCPUs shared by the client and the server.**
  No real network is involved, and the client competes with the server for the same cores.
- **The 5G, Wi-Fi and Bluetooth results come from a userspace emulator** (`linksim`: delay,
  jitter, a bandwidth cap and loss), not from real radio links.
- **The load client is closed-loop**, so under overload it can understate tail latency
  (coordinated omission). See [Reading the numbers honestly](#reading-the-numbers-honestly).

## Who is this for

- **Engineers and hiring teams looking for systems work.** Zap is a complete, measured example
  of low-level C++20: non-blocking sockets, an edge-triggered event loop per thread,
  connections owned by one thread so they need no locks, a slab allocator, backpressure and
  graceful shutdown. For a quick tour, read the numbers above, then
  [Design decisions](#design-decisions-and-why), then `src/net/event_loop.cpp` and
  `src/net/platform.cpp`. CI builds and tests it on x86-64, arm64, macOS, the iOS simulator
  and an Android emulator, with AddressSanitizer, UBSan and ThreadSanitizer.
- **Students and developers learning network programming.** Each component is small enough to
  read in one sitting, and this README explains why each choice was made, including two
  concurrency bugs the design avoids. The thread-per-connection `baseline_server` is there to
  compare against, and the dashboard's Benchmarks tab shows the two side by side.
- **Anyone curious how a server behaves on mobile hardware and wireless links.** The same code
  builds for Android on ARM, comes with a script that benchmarks each CPU cluster of a
  Snapdragon phone, and can run behind emulated 5G, Wi-Fi and Bluetooth links.
- **Not a production server.** It's an echo server with a minimal protocol (length-prefixed
  frames, no TLS, no authentication), built to demonstrate and measure techniques. For
  production, use nginx, Envoy, or a library such as Boost.Asio or libuv. Zap shows what they
  do underneath.

---

## Architecture

```mermaid
flowchart LR
    C[Clients] -->|SYN| A[Acceptor thread<br/>accept4 + signalfd]
    A -->|fd, round-robin<br/>mutex + eventfd| L0[EventLoop 0<br/>epoll ET]
    A --> L1[EventLoop 1<br/>epoll ET]
    A --> LN[EventLoop N-1<br/>epoll ET]
    L0 <-->|non-blocking<br/>recv / send| C
    L0 -->|submit task| P[(Bounded ThreadPool<br/>M workers)]
    P -->|post_completion<br/>mutex + eventfd| L0
    B[Browser] -->|GET / and /api/stats| H[Admin HTTP thread<br/>poll, localhost]
    H -.->|relaxed atomic reads| L0
```

| Component | File | What it does |
|---|---|---|
| `TcpServer` | `src/net/server.{hpp,cpp}` | Acceptor thread: `accept4` until `EAGAIN`, sets `TCP_NODELAY`, hands fds round-robin to loops. Handles SIGINT/SIGTERM via `signalfd` and shuts down gracefully. |
| OS layer | `src/net/platform.{hpp,cpp}` | The only platform-specific code: `epoll`, `eventfd`, `signalfd` and `accept4` on Linux and Android; `kqueue`, pipes, `EVFILT_SIGNAL` and `SO_NOSIGPIPE` on macOS and iOS. Chosen at compile time, so Linux pays nothing for it. |
| `EventLoop` | `src/net/event_loop.{hpp,cpp}` | One thread, one `epoll` instance (edge-triggered). Owns its connections end to end, so per-connection state needs **no locks**. |
| `ThreadPool` | `src/net/thread_pool.hpp` | Mutex + condition variable task queue with a **bounded** depth. `submit()` never blocks the I/O thread; it returns `false` when full. |
| `ChunkPool` / `Buffer` | `src/net/chunk_pool.hpp` | Per-loop slab allocator of 64-byte-aligned 16 KiB chunks plus a read/write-index buffer that borrows chunks lazily. |
| `AdminHttpServer` | `src/net/admin_http.{hpp,cpp}` | Minimal HTTP/1.1 endpoint on its own thread: serves the embedded dashboard at `/` and a JSON snapshot at `/api/stats`. Never touches the hot path. |
| Terminal theme | `src/net/term.{hpp,cpp}` | 24-bit color and rounded boxes for human-facing output; TTY-aware, honours `NO_COLOR`. |
| Protocol | `src/net/protocol.hpp` | Length-prefixed framing (`u32` big-endian length + payload), with a max-frame guard. |
| `Histogram` | `src/net/histogram.hpp` | HdrHistogram-style log-linear latency histogram: O(1) record, ~1.6% max error, mergeable across threads. |
| Dashboard | `web/dashboard.html` | One self-contained page (no CDN, no build step), compiled into the binary by CMake. |
| `load_client` | `src/apps/load_client.cpp` | Multi-threaded epoll load generator: thousands of non-blocking connects, pipelining, per-request RTT, JSON output. |
| `baseline_server` | `src/apps/baseline_server.cpp` | Naive blocking thread-per-connection server, kept for comparison. |
| CPU helpers | `src/net/cpu.{hpp,cpp}` | `--cpus` pinning through `sched_setaffinity` (Android's libc has no `pthread_setaffinity_np`), per-process CPU time and peak memory from `/proc`, and CPU clocks from cpufreq. |
| `linksim` | `src/apps/linksim.cpp` | Userspace link emulator (TCP proxy adding delay, jitter, a bandwidth cap and loss) used for the 5G, Wi-Fi and Bluetooth profiles. |

---

## Dashboard

Start the server with `--http-port`, then open the URL it prints (here http://127.0.0.1:9080):

```bash
./build/tcp_server --io-threads 4 --http-port 9080
```

The page polls `GET /api/stats` once a second and shows throughput, connections, memory,
per-loop balance, health counters and configuration. The **Benchmarks** tab explores the latest
`scripts/bench.py` results with hover tooltips and a table view for every chart.

![Benchmarks view](docs/dashboard-benchmarks.png)

**Works without a server, too.** Opened straight from disk (or anywhere `/api/stats` isn't
reachable), the Live tab plays back a real recorded session (`scripts/record_session.py`:
idle → 1,000 → 5,000 → 10,000 connections → pipelined burst), clearly labeled as a replay.

**Design.** Navy surfaces, a baby-blue accent, and every number in neon gold. The gold tones were
sampled from a reference image: a pale core `#fef8c3` fading through `#d2a350` to an amber halo
`#8e5920`, reproduced with a gradient fill plus layered glow. Panels use a Liquid-Glass-style
material: backdrop blur and saturation, a bright specular rim, and a highlight that follows the
pointer. A **Glass** slider in the top bar runs from clear to tinted, like the one Apple added in
iOS 27. Everything has rounded corners: 30px cards, capsule controls, rounded bar ends.

**Built to be read, not just looked at.**
- The chart colors (accent baby blue + de-emphasis slate) were checked with a palette validator
  against the glass surface: colorblind-simulated ΔE 17.3 and normal-vision ΔE 18.4 between the
  two series, and both clear 3:1 contrast.
- Every chart has a keyboard-navigable crosshair or per-bar focus, plus a **Table** toggle with
  the same numbers.
- Respects `prefers-reduced-motion`, `prefers-reduced-transparency` (solid panels),
  `prefers-contrast: more` and forced-colors mode.

**Secure by default.** The endpoint binds to `127.0.0.1` (use `--http-bind` to expose it), serves
a fixed set of routes with no filesystem access, caps request headers at 8 KiB, and sends a
strict `Content-Security-Policy`: the page can fetch only from its own origin and loads nothing
external. It's multiplexed with `poll()`, so an idle browser pre-connect can't hold up other
requests (there's a test for that).

| Route | Response |
|---|---|
| `GET /` | the dashboard (embedded at build time, byte-identical to `web/dashboard.html`) |
| `GET /api/stats` | JSON: totals, per-loop counters, config, RSS, thread count, monotonic timestamp |
| `GET /healthz` | `ok` |

## Terminal output

On a terminal, `tcp_server` and `load_client` print the same palette: baby-blue labels, gold
numbers, navy rounded boxes. Piped output keeps the plain grep-friendly format, `--json` is never
styled, `NO_COLOR=1` turns color off, and `FORCE_COLOR=1` forces it (CI logs, screenshots).

![Terminal output](docs/terminal.png)

---

## Design decisions (and why)

**Concurrency model: one loop per thread, connections pinned to a loop.** A connection's
buffers are only ever touched by the thread that owns its loop, so the hot path has no mutexes
and no atomics apart from relaxed per-loop counters. The only cross-thread handoffs are
(1) acceptor → loop (new fds) and (2) worker → loop (finished results). Both use a short
mutex-guarded inbox plus an `eventfd` wakeup. Wakeups are **coalesced**: a flag means at most
one `write(eventfd)` per batch, not one per item.

**Edge-triggered epoll, done correctly.** With `EPOLLET` you're notified once per state
change, so the loop must read until `EAGAIN`, or until a short read, which `epoll(7)`
guarantees means the stream socket is drained. Reads are budgeted (`high_water` bytes per round)
so one fire-hose client can't starve the others or balloon its buffer. If `EPOLLRDHUP` is set
we keep reading until `recv()` returns 0, so EOF is never missed.

**Backpressure, both directions.** If a connection's output buffer (client not reading) or
input buffer (requests queued behind an in-flight worker task) passes `high_water`, the loop
drops `EPOLLIN` for that fd. When it drains, `EPOLL_CTL_MOD` re-arms it, and the kernel
re-evaluates readiness, so data that arrived meanwhile fires immediately. The worker pool is
bounded too: when `submit()` fails the request runs inline and `pool_rejections` is counted.
Overload shows up as a metric instead of unbounded memory growth.

**Memory management.**
- *Slab allocator per loop.* `ChunkPool` hands out cache-line-aligned 16 KiB chunks from an
  intrusive LIFO free list (the hottest chunk is reused first). No locks, because it's per loop.
- *Lazy buffers.* A `Buffer` takes a chunk only when it has bytes to hold and returns it as
  soon as it's empty. **Idle connections hold zero buffer memory**, which is why RSS at
  10,000 connections is 5.5 MB (the dashboard shows "0 buffers in use" between requests).
  Frames bigger than a chunk spill to a doubling heap buffer.
- *Pooled `Connection` objects.* They're slab-allocated and recycled, never freed while the
  loop runs.

**Observability off the hot path.** Each loop publishes counters as relaxed atomics on its own
cache line (no false sharing). The HTTP thread only reads them; it never takes a loop lock or
wakes a loop, so watching the dashboard costs the I/O threads nothing. Rates are computed in the
browser from consecutive snapshots using the server's monotonic clock, so a slow poll can't skew
them.

**Two subtle bugs this design avoids** (good interview material):
1. *Stale pointer within one `epoll_wait` batch.* If connection A is closed while handling event
   3 of a batch, event 7 may still point at A's memory. Recycling A immediately could hand that
   memory to a *new* connection, and event 7 would act on the wrong socket. Fix: closed
   connections are released only **after** the batch (`to_free_`).
2. *Stale worker completions.* A worker may finish a request after its connection has closed
   and the slot has been reused. Each connection carries a generation `id`. Completions carry
   the id they were issued with and are dropped on mismatch. Because `Connection` memory is never
   freed while the loop lives, the pointer itself is always safe to read.

**Ordering.** In worker-pool mode a connection has at most one request in flight. The next
pipelined request is parsed only after the previous reply is queued, so responses keep request
order (verified by tests) without a reorder buffer.

**Robustness details.** `MSG_NOSIGNAL` on every send (a vanished peer gives `EPIPE`, not a
process-killing `SIGPIPE`). A max-frame check stops a hostile 4 GiB length prefix. Half-close
is supported (a client can `shutdown(SHUT_WR)` and still get its reply). For `EMFILE` the
server uses the classic reserve-fd trick: free a spare fd, accept and close the pending
connection, then re-reserve. Without it, the listen socket stays readable forever and the
acceptor busy-loops. The HTTP endpoint half-closes and drains before `close()` so a response is
never cut short by a RST.

---

## Build and run

Requires Linux or macOS, CMake ≥ 3.16, and GCC ≥ 11 or Clang ≥ 14 (C++20). For macOS and the
iOS simulator, see [macOS and iOS](#macos-and-ios).

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j

# Terminal 1: server with the dashboard (Ctrl-C for graceful shutdown + final stats)
./build/tcp_server --port 9000 --io-threads 4 --http-port 9080 --stats 1

# Terminal 2: 1,000 connections for 10 s
ulimit -n 20000
./build/load_client --port 9000 --conns 1000 --threads 2 --duration 10 --size 64
```

Server options: `--io-threads N`, `--workers N` (0 = handle inline), `--work-us N` (simulated
CPU work), `--block-us N` (simulated blocking call such as a DB query), `--queue N`,
`--max-frame BYTES`, `--stats SECONDS`, `--http-port N`, `--http-bind ADDR`, `--cpus LIST`
(run only on these CPUs, e.g. `4-7`; the default event-loop count follows the allowed CPUs).
Client options: `--conns`, `--threads`, `--duration`, `--warmup`, `--size`, `--pipeline`,
`--json`, plus `--rate N` (cap the total send rate, to compare CPU use at the same load),
`--cpus LIST`, `--server-pid PID` (report that process's CPU time, requests per CPU-second and
peak memory over the measured window) and `--sample-cpus LIST` (average those CPUs' clocks).

## Tests

```bash
./build/tests
cmake -S . -B build-asan -DSANITIZE=address,undefined && cmake --build build-asan --target tests && ./build-asan/tests
cmake -S . -B build-tsan -DSANITIZE=thread            && cmake --build build-tsan --target tests && ./build-tsan/tests
```

Unit tests cover framing (every partial-frame cut point, oversized rejection), the chunk pool
(alignment, reuse, no growth on reuse), buffers (lazy acquire, heap spill, compaction), the
histogram (bucket monotonicity, percentile error < 2%, merge), the thread pool (10,000 tasks,
bounded-queue rejection), terminal formatting (digit grouping, ANSI-aware width, aligned
boxes), and the CPU helpers (CPU-list parsing, pinning a thread and reading it back, process CPU
time and memory from `/proc`); 17 tests in all. Integration tests run a real server in-process
in **both inline and worker-pool modes** and check: byte-at-a-time writes, 300 pipelined frames of mixed sizes (0 B to 100 KB) returned
in order, 400 concurrent clients across 16 threads, protocol-error disconnects, half-close, and
that every buffer chunk is back in its pool afterwards. The HTTP test checks `/api/stats` against
real connections, that `/` is byte-identical to the embedded page with a CSP header, 404/405/400
handling, `HEAD`, and that an idle pre-connect doesn't block other requests.
All pass clean under **AddressSanitizer + UBSan** and **ThreadSanitizer**.

## ARM (aarch64)

The code has no x86-specific parts, and CI builds and tests it on both x86-64 and arm64
(GitHub's `ubuntu-24.04-arm` runners), including ThreadSanitizer on arm64, where the weaker
memory model makes data races easier to expose. To cross-compile locally:

```bash
sudo apt install g++-aarch64-linux-gnu qemu-user
cmake -S . -B build-arm -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE=cmake/aarch64-linux-gnu.cmake
cmake --build build-arm -j
QEMU_LD_PREFIX=/usr/aarch64-linux-gnu qemu-aarch64 build-arm/tests
```

All tests pass this way. Emulated runs only prove correctness: performance numbers from
`qemu` are meaningless. For real arm64 numbers, run the **CI** workflow manually
(Actions, "Run workflow", tick *benchmark*): it runs `scripts/bench.py` on an x86-64 and an arm64
runner and uploads `results.json` and `BENCHMARKS.md` for each as artifacts. Shared CI runners
are noisy and small, so treat those as an architecture comparison, not as peak throughput.

## Android (Snapdragon phones)

Android runs a Linux kernel, so `epoll`, `eventfd`, `signalfd` and `timerfd` behave as they do on
a server, and Zap builds with the Android NDK without platform-specific code paths. Two choices
keep it that way: CPU pinning uses `sched_setaffinity` before any thread starts (new threads
inherit the mask), because Android's libc (Bionic) has no `pthread_setaffinity_np`; and `linksim`
times deliveries with a `timerfd` instead of `epoll_pwait2`, which older Android libcs lack. The
minimum is Android 10 (API 29). CI builds `arm64-v8a` and `x86_64` with the NDK on every push,
uploads the binaries as artifacts (`zap-android-arm64-v8a`), and runs the unit tests and a short
benchmark inside an x86_64 Android emulator.

### Benchmark it on a phone

On the phone, enable Developer options, then USB debugging and Stay awake. On a Mac:

```bash
brew install cmake
brew install --cask android-platform-tools android-ndk
scripts/android_build.sh
adb devices
python3 scripts/bench_android.py
```

Accept the USB debugging prompt on the phone the first time `adb devices` runs. An NDK installed
through Android Studio (SDK Manager, SDK Tools, NDK) is found automatically. To skip the NDK, download
the `zap-android-arm64-v8a` artifact from a CI run and pass its folder with `--build`.

The script pushes the binaries to a `zap` folder in `/data/local/tmp` (nothing is installed, and
`--cleanup` removes it), runs the unit tests on the phone, reads the CPU clusters (frequency
domains) from sysfs, and then measures, in about ten minutes (`--quick` takes about one):

- **One core of each cluster.** The server is pinned to a single core of each cluster and the load
  client to two of the fastest cores outside it, at full load. It reports requests/s, latency,
  requests per CPU-second, the core's average clock during the run, and approximate CPU cycles per
  request.
- **A fixed load.** The same cores at 10% and 50% of the slowest core's maximum, to compare CPU use
  and latency when nothing is saturated.
- **1,000 connections** with the server on the fastest half of the cores.

Runs are interleaved across clusters and repeated (the median is kept) with cool-downs between
them, and the battery temperature is logged, because phones throttle as they warm up. Results go to
`results/ANDROID.md` and `results/android.json` and appear as a new section of the dashboard's
Benchmarks tab.

### No Android phone? Use Qualcomm Device Cloud

[Qualcomm Device Cloud](https://qdc.qualcomm.com/) lends real Snapdragon devices for free (sign in
with a Qualcomm ID and request minutes for a device), and its mobile sessions expose `adb` through an
SSH tunnel, so the benchmark runs unchanged:

1. Create an SSH key if you don't have one (`ssh-keygen -t ed25519`) and add the public key in QDC.
2. Start an interactive session on a mobile device and open its Connect dialog, which shows an
   ADB port and a session ID.
3. In one terminal, open the tunnel and leave it running (replace `ADB_PORT` and `SESSION_ID`):

```bash
ssh -i ~/.ssh/id_ed25519 -L ADB_PORT:saSESSION_ID.sa.svc.cluster.local:5037 -N sshtunnel@ssh.qdc.qualcomm.com
```

4. In a second terminal, from this repository:

```bash
adb -P ADB_PORT devices
python3 scripts/bench_android.py --adb-port ADB_PORT
```

If the tunnel reports "Permission denied" because the port is taken by your local adb server, run
`adb kill-server` and start the tunnel again. Samsung's Remote Test Lab (Galaxy phones, through its
Remote Debug Bridge) and AWS Device Farm work the same way; some Galaxy models use Exynos chips
rather than Snapdragon, and the script prints the chip it finds.

**What this measures, and what it doesn't.** Server and client both run on the phone over
loopback, so this is about how each kind of core handles the server's work (system calls, the TCP
stack, the event loop), not about the radio. Cycles per request (CPU time × average clock ÷
requests) is an estimate: it includes kernel networking work for both directions, and the clock is
sampled every 100 ms. Some phones don't let `adb` read CPU clocks; the dashboard then shows
requests per CPU-second instead. Clusters are labelled by core count and clock rather than "big"
and "little", since recent Snapdragon 8 Elite chips pair two prime cores with six performance cores
and have no small efficiency cores. If the phone confines the `adb` shell to some cores (its
cpuset), the script uses those and records which.

## macOS and iOS

**Status: verified on macOS and the iOS simulator.** CI builds the kqueue backend on an Apple
Silicon macOS runner and passes the unit and integration tests, a loopback load test,
AddressSanitizer + UBSan and ThreadSanitizer there, and runs the tests inside a simulated iPhone.

Everything platform-specific lives in `src/net/platform.{hpp,cpp}`, which picks `epoll` on Linux
and Android and `kqueue` on macOS and iOS at compile time. On Apple platforms the event loop uses
edge-triggered `EV_CLEAR` filters, wakes other threads through a pipe instead of an `eventfd`,
receives Ctrl-C as an `EVFILT_SIGNAL` event instead of through `signalfd`, sets `SO_NOSIGPIPE`
where Linux passes `MSG_NOSIGNAL`, and reads memory and thread counts from Mach task info instead
of `/proc`. To build and run it on a Mac:

```bash
brew install cmake
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./build/tests
./build/tcp_server --http-port 9080
```

Then, in a second terminal, run `./build/load_client --conns 1000` and open http://127.0.0.1:9080
to watch it live. The CI workflow has jobs that run the tests, a loopback load test,
AddressSanitizer + UBSan and ThreadSanitizer on an Apple Silicon macOS runner, and that
cross-compile the tests for the iOS simulator and run them inside a simulated iPhone.

Differences on Apple platforms: there is no CPU affinity API, so `--cpus` reports that pinning is
unsupported (Apple's scheduler places threads on performance or efficiency cores by quality of
service instead); `--server-pid` sampling only covers the client's own process; and `linksim` and
`netem_profiles.sh` are Linux-only. For testing, `-DZAP_FORCE_KQUEUE=ON` builds the kqueue backend
on Linux against libkqueue (enough for the unit and integration tests; use a Mac for load tests).

## Network profiles (5G, Wi-Fi, Bluetooth)

Zap speaks TCP, so anything that carries IP can carry it. To see how it behaves over wireless
links, `scripts/bench_links.py` runs the server behind **linksim**, a small userspace link
emulator, and measures each profile with the same load client:

```bash
python3 scripts/bench_links.py
```

It takes about 4 minutes (`--quick`: about 30 s) and writes `results/links.json` and
`results/LINKS.md`.

| Profile | RTT | Jitter | Loss | Up / down |
|---|---|---|---|---|
| Wi-Fi 6, good signal | 6 ms | 4 ms | 0.2% | 300 / 400 Mbit/s |
| 5G mid-band, good coverage | 25 ms | 15 ms | 0.3% | 60 / 250 Mbit/s |
| 5G cell edge or congested | 60 ms | 40 ms | 1.5% | 8 / 40 Mbit/s |
| Bluetooth Classic (PAN) | 45 ms | 25 ms | 1.0% | 1 / 1 Mbit/s |

The values are approximations taken from published measurement ranges (field studies of deployed
5G report roughly 6 to 40 ms round trips with large jitter spikes), not guarantees. Edit
`scripts/link_profiles.json` to model a specific network. Bluetooth Classic carries IP over its PAN
profile, with at most 7 active peers, so that profile stops at 7 connections.

What the results show: with one request in flight per connection, throughput is connections divided
by RTT until the link's bandwidth runs out (the `model req/s` column in `results/LINKS.md`), so
Wi-Fi 6 with 128 connections handles about 20,000 req/s and a poor 5G cell about 1,900. Loss does
not lower the median much but pushes p99 up several times (about 240 ms on the poor cell), because a
lost packet stalls everything behind it on that connection. With 4 KiB payloads the slow links hit
their bandwidth cap and latency becomes queueing delay.

**Limits of the emulation.** linksim models delay, jitter, a shared bandwidth cap per direction and
loss; it does not model radio behaviour such as handover, interference, retransmission scheduling
or power saving. It is a proxy, so it terminates both TCP connections and cannot drop real packets:
a lost chunk is instead delayed by a retransmission penalty of max(3 x RTT, 30 ms), capped at
200 ms. The TCP handshake is not delayed. For packet-level realism on a Linux machine with
`sch_netem`, `sudo scripts/netem_profiles.sh wifi6` (or `5g_mid`, `5g_edge`, `bt_classic`) applies
the same profiles to the loopback interface with the kernel's emulator, and `clear` removes them.

## Benchmarks

```bash
python3 scripts/bench.py
python3 scripts/record_session.py
cmake --build build
python3 scripts/screenshots.py
```

`bench.py` (about 4 minutes) writes `results/` and embeds the data in the dashboard;
`record_session.py` (about 70 s) records the replay timeline; rebuilding re-embeds the updated
dashboard in `tcp_server`; `screenshots.py` (optional, needs Playwright) regenerates `docs/*.png`.

Full tables are in [`results/BENCHMARKS.md`](results/BENCHMARKS.md). Highlights:

**A. Connection scaling.** See the table at the top. The reactor's throughput degrades
gracefully (221k → 163k req/s from 100 to 10,000 connections). Thread-per-connection falls from
125k to 61k req/s, under half the reactor's rate, paying for 10,000 kernel threads in context
switches and stack memory.

**B. Payload size.** 100 connections, 1 I/O thread: from 199k req/s at 64 B to **2.4 GB/s** of
echo traffic per direction at 64 KiB payloads, where the bottleneck shifts from syscalls to
memory bandwidth.

**C. Pipelining.** Keeping 64 requests in flight per connection raises throughput from 189k
to **5.9 million req/s**. Each `recv`/`send` now moves many frames, so syscall cost is
amortized. That's the same reason real protocols (Redis, HTTP/2, FIX sessions) batch.

**D. When a worker pool helps.** If each request makes a 1 ms blocking call (simulating a
database or downstream RPC), handling it inline stalls the whole event loop: 848 req/s. Moving
it to a bounded pool of 128 workers gives **73,612 req/s (87×)** while the I/O thread keeps
servicing sockets. Throughput scales with pool size until it nears the 200-connection ceiling.

### Reading the numbers honestly
- **Latency at high connection counts follows Little's Law.** In a closed loop with *C*
  connections each holding one request, latency ≈ *C* / throughput. At 10,000 connections:
  10,000 / 163,373 ≈ 61 ms, which matches the measured 60 ms p50. The milliseconds are queueing,
  not slowness: unloaded round-trips are ~41 µs (p50 at 10 connections).
- **Client and server share 2 vCPUs on loopback**, so absolute numbers are a lower bound and
  vary a little between machines and runs. On separate machines with more cores, raise
  `--io-threads` on the server and `--threads` on the client.
- **Closed-loop load generators under-report tail latency** under overload (coordinated
  omission), because a slow response delays the next send. An open-loop, fixed-rate mode is
  listed below as future work.

---

## Possible extensions
- `SO_REUSEPORT` with one listening socket per loop (the kernel load-balances accepts; no acceptor handoff)
- `io_uring` backend with multishot `recv` and registered buffers, benchmarked against epoll
- Lock-free MPSC queue for loop inboxes instead of mutex + vector swap
- Pinning each event loop to its own core (today `--cpus` pins the whole process), and NUMA-aware pools
- Energy per request on the phone, from battery current while unplugged (over wireless `adb`)
- Open-loop (constant-rate) load generation to measure latency without coordinated omission
- Server-side latency histograms on the dashboard, and a Prometheus `/metrics` endpoint
- `writev` / zero-copy send (`MSG_ZEROCOPY`) for large payloads
- TLS via OpenSSL BIO pairs on top of the same event loop

## Layout
```
src/net/        core library (netcore): event loop, server, thread pool, buffers, protocol,
                histogram, HTTP endpoint, terminal theme, CPU helpers, OS layer (epoll / kqueue)
src/apps/       tcp_server, load_client, baseline_server, linksim
web/            dashboard.html (embedded into tcp_server at build time)
tests/          unit + integration tests (no external framework)
scripts/        bench.py, bench_links.py, link_profiles.json, netem_profiles.sh, record_session.py, screenshots.py,
                dashboard_data.py, android_build.sh, bench_android.py, android/run_one.sh (runs on the phone)
results/        BENCHMARKS.md, results.json, session.json, LINKS.md, links.json
                (ANDROID.md and android.json after a phone run)
docs/           README images
cmake/          aarch64-linux-gnu.cmake (cross-compile toolchain for Linux on ARM)
.github/        CI: Linux x86-64 and arm64, macOS, the iOS simulator, sanitizers, Android NDK builds
                and an Android emulator run
```
