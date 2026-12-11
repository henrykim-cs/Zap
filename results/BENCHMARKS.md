# Benchmark results

Machine: x86_64, Intel(R) Xeon(R) Processor @ 2.10GHz, 2 vCPUs, Linux 6.18.44-fc-v1422. Client and server run on the same machine over loopback, so they compete for the same cores. Closed loop: each connection sends its next request when the previous reply arrives.

## A. Connection scaling: epoll reactor vs thread-per-connection

| Connections | epoll req/s | epoll p50 / p99 (µs) | epoll RSS | thread/conn req/s | thread/conn p50 / p99 (µs) | thread/conn RSS | thread/conn threads |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 10 | 205,542 | 41 / 110 | 4.0 MB | 100,459 | 92 / 291 | 3.7 MB | 11 |
| 100 | 221,071 | 389 / 1,016 | 4.0 MB | 125,026 | 770 / 1,393 | 4.9 MB | 101 |
| 1,000 | 204,426 | 4,325 / 10,224 | 4.2 MB | 106,300 | 9,175 / 12,845 | 16.2 MB | 1,001 |
| 5,000 | 185,484 | 24,904 / 48,234 | 4.8 MB | 70,925 | 67,109 / 98,566 | 66.8 MB | 5,001 |
| 10,000 | 163,373 | 60,293 / 81,789 | 5.5 MB | 60,528 | 157,286 / 201,327 | 130.2 MB | 10,001 |

## B. Payload size (100 connections, epoll, 1 I/O thread)

| Payload | req/s | MB/s (one direction) | p50 (µs) | p99 (µs) |
|---:|---:|---:|---:|---:|
| 64 B | 199,298 | 13.6 | 479 | 1,016 |
| 512 B | 201,441 | 103.9 | 442 | 999 |
| 4,096 B | 184,009 | 754.4 | 463 | 1,393 |
| 16,384 B | 123,973 | 2,031.7 | 762 | 1,475 |
| 65,536 B | 36,792 | 2,411.4 | 2,523 | 5,702 |

## C. Pipelining (100 connections, 64 B)

| Requests in flight per conn | req/s | p50 (µs) | p99 (µs) |
|---:|---:|---:|---:|
| 1 | 188,576 | 479 | 1,147 |
| 4 | 764,487 | 483 | 1,425 |
| 16 | 2,849,717 | 471 | 1,229 |
| 64 | 5,919,552 | 909 | 2,130 |

## D. Worker pool vs inline when each request makes a 1 ms blocking call (200 connections)

| Server config | req/s | p50 (µs) | p99 (µs) |
|---|---:|---:|---:|
| inline, 1 I/O thread | 848 | 226,492 | 260,047 |
| inline, 2 I/O threads | 1,735 | 113,246 | 116,392 |
| pool, 8 workers | 7,132 | 27,787 | 31,195 |
| pool, 32 workers | 28,953 | 6,816 | 7,995 |
| pool, 128 workers | 73,612 | 2,687 | 5,702 |
