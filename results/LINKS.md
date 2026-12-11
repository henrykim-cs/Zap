# Network profile results

Machine: x86_64, Intel(R) Xeon(R) Processor @ 2.30GHz, 2 vCPUs, Linux 6.18.44-fc-v1478. Server, link emulator and load client share one machine over loopback. Closed loop, one request in flight per connection, echo workload. The link is emulated (delay, jitter, shared bandwidth, loss), not a real radio.

## Direct (no emulation)

| payload | connections | req/s | model req/s | p50 ms | p99 ms | max ms |
|---|---|---|---|---|---|---|
| 64 B | 1 | 29,848 | - | 0.03 | 0.06 | 1.3 |
| 64 B | 16 | 156,207 | - | 0.11 | 0.20 | 5.3 |
| 64 B | 128 | 204,136 | - | 0.56 | 3.64 | 5.8 |
| 64 B | 512 | 267,109 | - | 1.69 | 5.37 | 9.1 |
| 4096 B | 1 | 32,959 | - | 0.03 | 0.05 | 0.7 |
| 4096 B | 16 | 163,567 | - | 0.11 | 0.17 | 5.2 |
| 4096 B | 128 | 148,509 | - | 0.82 | 4.39 | 8.5 |
| 4096 B | 512 | 193,436 | - | 2.56 | 6.03 | 9.3 |

## Wi-Fi 6, good signal
RTT 6 ms, jitter 4 ms, loss 0.2%, up 300 / down 400 Mbit/s. Indoor Wi-Fi 6 measurements show single-digit millisecond latency and hundreds of Mbit/s close to the access point.

| payload | connections | req/s | model req/s | p50 ms | p99 ms | max ms |
|---|---|---|---|---|---|---|
| 64 B | 1 | 149 | 167 | 6.49 | 10.35 | 38.9 |
| 64 B | 16 | 2,490 | 2,667 | 6.36 | 9.96 | 39.7 |
| 64 B | 128 | 20,206 | 21,333 | 6.23 | 9.83 | 63.3 |
| 64 B | 512 | 67,779 | 85,333 | 7.34 | 14.02 | 68.4 |
| 4096 B | 1 | 146 | 167 | 6.75 | 10.22 | 40.1 |
| 4096 B | 16 | 2,331 | 2,667 | 6.55 | 35.13 | 40.0 |
| 4096 B | 128 | 9,122 | 9,146 | 13.76 | 42.47 | 75.5 |
| 4096 B | 512 | 9,045 | 9,146 | 56.10 | 83.89 | 116.9 |

## 5G mid-band, good coverage
RTT 25 ms, jitter 15 ms, loss 0.3%, up 60 / down 250 Mbit/s. Field studies of deployed 5G report round-trip latency of roughly 6 to 40 ms, with jitter spikes far above that, and uplink well below downlink.

| payload | connections | req/s | model req/s | p50 ms | p99 ms | max ms |
|---|---|---|---|---|---|---|
| 64 B | 1 | 39 | 40 | 25.69 | 39.32 | 39.8 |
| 64 B | 16 | 618 | 640 | 25.69 | 39.32 | 109.3 |
| 64 B | 128 | 4,962 | 5,120 | 25.43 | 38.80 | 112.0 |
| 64 B | 512 | 19,846 | 20,480 | 25.43 | 39.32 | 185.5 |
| 4096 B | 1 | 37 | 40 | 27.26 | 39.32 | 113.9 |
| 4096 B | 16 | 584 | 640 | 26.21 | 101.71 | 113.7 |
| 4096 B | 128 | 1,804 | 1,829 | 69.21 | 144.70 | 157.5 |
| 4096 B | 512 | 1,727 | 1,829 | 281.02 | 352.32 | 426.4 |

## 5G cell edge or congested
RTT 60 ms, jitter 40 ms, loss 1.5%, up 8 / down 40 Mbit/s. A deliberately poor cell: more delay, much more jitter, and about 1.5% loss.

| payload | connections | req/s | model req/s | p50 ms | p99 ms | max ms |
|---|---|---|---|---|---|---|
| 64 B | 1 | 13 | 17 | 67.11 | 255.85 | 261.8 |
| 64 B | 16 | 243 | 267 | 61.34 | 239.08 | 267.1 |
| 64 B | 128 | 1,923 | 2,133 | 61.34 | 247.46 | 426.1 |
| 64 B | 512 | 7,679 | 8,533 | 61.34 | 247.46 | 454.8 |
| 4096 B | 1 | 13 | 17 | 63.96 | 236.98 | 264.2 |
| 4096 B | 16 | 182 | 244 | 71.30 | 276.82 | 437.6 |
| 4096 B | 128 | 219 | 244 | 511.71 | 729.81 | 866.8 |
| 4096 B | 512 | 143 | 244 | 2097.15 | 2281.70 | 2439.2 |

## Bluetooth Classic (PAN)
RTT 45 ms, jitter 25 ms, loss 1.0%, up 1.0 / down 1.0 Mbit/s. Bluetooth Classic carries IP over the PAN profile at about 1 to 2 Mbit/s of real throughput, and a piconet has at most 7 active peers.

| payload | connections | req/s | model req/s | p50 ms | p99 ms | max ms |
|---|---|---|---|---|---|---|
| 64 B | 1 | 19 | 22 | 49.28 | 188.74 | 194.9 |
| 64 B | 4 | 79 | 89 | 46.66 | 176.16 | 194.9 |
| 64 B | 7 | 146 | 156 | 46.66 | 70.25 | 181.8 |
| 4096 B | 1 | 8 | 22 | 115.34 | 132.12 | 247.4 |
| 4096 B | 4 | 28 | 30 | 131.07 | 268.44 | 388.3 |
| 4096 B | 7 | 29 | 30 | 228.59 | 369.10 | 505.1 |

*model req/s* is connections / RTT, capped by the slower link direction (Little's law). Loss and jitter push measured values below it.
