# High-Performance Multithreaded TCP Server (C++20, Linux epoll)

A from-scratch TCP server built on non-blocking sockets and edge-triggered `epoll`, with a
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

---

## Dashboard

Start the server with `--http-port` and open the URL it prints:

```bash
./build/tcp_server --io-threads 4 --http-port 9080      # then open http://127.0.0.1:9080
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

Requires Linux, CMake ≥ 3.16, and GCC ≥ 11 or Clang ≥ 14 (C++20).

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
`--max-frame BYTES`, `--stats SECONDS`, `--http-port N`, `--http-bind ADDR`.
Client options: `--conns`, `--threads`, `--duration`, `--warmup`, `--size`, `--pipeline`,
`--json`.

## Tests

```bash
./build/tests                                                       # 15 tests
cmake -S . -B build-asan -DSANITIZE=address,undefined && cmake --build build-asan --target tests && ./build-asan/tests
cmake -S . -B build-tsan -DSANITIZE=thread            && cmake --build build-tsan --target tests && ./build-tsan/tests
```

Unit tests cover framing (every partial-frame cut point, oversized rejection), the chunk pool
(alignment, reuse, no growth on reuse), buffers (lazy acquire, heap spill, compaction), the
histogram (bucket monotonicity, percentile error < 2%, merge), the thread pool (10,000 tasks,
bounded-queue rejection), and terminal formatting (digit grouping, ANSI-aware width, aligned
boxes). Integration tests run a real server in-process in **both inline and worker-pool modes**
and check: byte-at-a-time writes, 300 pipelined frames of mixed sizes (0 B to 100 KB) returned
in order, 400 concurrent clients across 16 threads, protocol-error disconnects, half-close, and
that every buffer chunk is back in its pool afterwards. The HTTP test checks `/api/stats` against
real connections, that `/` is byte-identical to the embedded page with a CSP header, 404/405/400
handling, `HEAD`, and that an idle pre-connect doesn't block other requests.
All pass clean under **AddressSanitizer + UBSan** and **ThreadSanitizer**.

## Benchmarks

```bash
python3 scripts/bench.py            # ~4 minutes; writes results/ and embeds the data in the dashboard
python3 scripts/record_session.py   # ~70 s; records the replay timeline
cmake --build build                 # re-embed the updated dashboard
python3 scripts/screenshots.py      # optional: regenerate docs/*.png (needs Playwright)
```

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
- CPU pinning (`pthread_setaffinity_np`) and NUMA-aware pools
- Open-loop (constant-rate) load generation to measure latency without coordinated omission
- Server-side latency histograms on the dashboard, and a Prometheus `/metrics` endpoint
- `writev` / zero-copy send (`MSG_ZEROCOPY`) for large payloads
- TLS via OpenSSL BIO pairs on top of the same event loop

## Layout
```
src/net/        core library (netcore): event loop, server, thread pool, buffers, protocol,
                histogram, HTTP endpoint, terminal theme
src/apps/       tcp_server, load_client, baseline_server
web/            dashboard.html (embedded into tcp_server at build time)
tests/          unit + integration tests (no external framework)
scripts/        bench.py, record_session.py, screenshots.py, dashboard_data.py
results/        BENCHMARKS.md, results.json, session.json
docs/           README images
```
