# Benchmark report

What LLMGate sustains on a small machine, and what the epoll server engine buys over the default thread-per-connection one. Every number here comes from one scripted run, and the raw rows are committed in [`data/benchmark-2026-12-18.csv`](../data/benchmark-2026-12-18.csv).

## Summary

- **Both engines serve 100,000+ requests per second** from the cache on a 4-vCPU virtual machine, with zero failed (non-2xx) responses in all 48 runs.
- **epoll wins when many clients are connected.** With 200 to 1000 connections it is 1.6x to 1.7x faster than the default engine and its p99 latency is 50 to 80 times lower (about 3 to 17 ms against 0.18 to 1.2 s).
- **epoll loses with few clients.** With 10 connections the default engine is about 1.5x faster. The default stays the default for that reason, and `server.backend` selects the engine.
- **A cache miss costs roughly 10 to 18 percent throughput** on both engines (the one exception is epoll at 50 connections, where the two scenarios are within noise), against a mock provider that answers instantly. A real model takes hundreds of milliseconds to seconds, so the provider dominates real latency (see Limits).

![Throughput](img/bench-throughput.png)

![Tail latency](img/bench-latency-p99.png)

Bars are medians of 3 runs; whiskers show the lowest and highest run.

## Setup

| | |
|---|---|
| Machine | Ubuntu 24.04.5 ARM64 virtual machine (VMware on a MacBook Air M2), 4 vCPUs, 3.8 GB RAM, kernel 7.0.0-43 |
| Build | `-DCMAKE_BUILD_TYPE=Release`, commit `0e48250` |
| Load generator | wrk 4.1.0, 2 threads, **running on the same VM as the server** |
| Per run | 10 s, 3 repetitions per cell, a fresh server for every run |
| Provider | built-in mock provider (answers instantly, never fails) |
| Server | `max_connections` 20000, epoll with 8 worker threads, request logging off |
| Requests | `POST /v1/chat`, one 1-message prompt, API key in the header |

Scenarios:

- **cache hit**: every request has the same body, so after the first one the answer comes from the in-memory cache. This measures the server engine, parsing, auth and rate limiting.
- **cache miss**: every request has a unique prompt, so each one goes through the circuit breaker to the mock provider and is then stored in the cache.

Reproduce it:

```
cmake -B build-linux-release -DCMAKE_BUILD_TYPE=Release
cmake --build build-linux-release -j2
bash tools/bench_report.sh
python3 tools/bench_charts.py bench-results/report-<stamp>.csv docs/img
```

## Results: cache hit

| connections | httplib req/s | epoll req/s | epoll / httplib | httplib p50 | epoll p50 | httplib p99 | epoll p99 |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 10 | 123,013 | 80,081 | 0.65x | 60 µs | 113 µs | 3.0 ms | 241 µs |
| 50 | 111,775 | 136,582 | 1.22x | 89 µs | 342 µs | 42.8 ms | 732 µs |
| 200 | 110,437 | 176,745 | 1.60x | 109 µs | 1.0 ms | 178.5 ms | 3.5 ms |
| 1000 | 105,244 | 164,795 | 1.57x | 119 µs | 5.6 ms | 948.0 ms | 11.9 ms |

## Results: cache miss

| connections | httplib req/s | epoll req/s | epoll / httplib | httplib p50 | epoll p50 | httplib p99 | epoll p99 |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 10 | 111,526 | 73,423 | 0.66x | 66 µs | 122 µs | 3.5 ms | 236 µs |
| 50 | 100,857 | 141,970 | 1.41x | 105 µs | 304 µs | 54.6 ms | 990 µs |
| 200 | 90,831 | 152,584 | 1.68x | 156 µs | 1.1 ms | 238.3 ms | 3.1 ms |
| 1000 | 89,094 | 149,264 | 1.68x | 132 µs | 5.6 ms | 1.16 s | 16.9 ms |

p50 and p99 are the median and 99th-percentile latency reported by wrk. Each cell is the median of 3 runs.

## Reading the numbers

**Why epoll is faster at 200+ connections (an interpretation, not measured separately).** The default engine gives each connection its own thread. With hundreds of connections on 4 CPUs the threads spend time being switched in and out. The epoll engine keeps a small fixed set of workers and only wakes them for ready sockets, so the CPUs spend more of their time on requests.

**Why httplib's p50 looks excellent while its p99 reaches a second.** At 1000 connections its median latency is about 0.12 ms but its p99 is about 0.95 s. Throughput says the average request should take about 1000 / 105,000 = 9.5 ms, far above the median, so the average is dominated by a slow tail. The likely cause is that some connections get served again and again while others wait a long time for a turn. epoll has p50 about 5.6 ms and p99 about 12 ms, the same as 1000 / 165,000 = 6 ms, so its requests are all about equally slow and none are starved. The tail is what a user notices, which is why p99 matters more than p50 here. The scheduling explanation is my reading of the numbers; I did not trace it.

**Why epoll is slower at 10 connections (also an interpretation).** Each request has to be handed from the event loop to a worker thread and back. With only 10 clients there is no crowd to protect against, so that hand-off is pure overhead and p50 goes from 60 to 113 microseconds. The work per request is tiny here, so even a small fixed cost shows up.

**Socket errors.** wrk logged a socket error in 4 of the 6 httplib runs at 1000 connections (2 cache-hit and 2 cache-miss runs). epoll had none in any run. wrk does not say which kind of error these were, so I only report that they happened.

## Limits of this benchmark

- **The load generator shares the CPUs with the server.** wrk takes part of the 4 vCPUs, so the server could probably do more on a dedicated machine. Both engines pay the same penalty, so the comparison is still fair, but the absolute numbers are conservative.
- **A virtual machine on a laptop is noisy.** The 3 repetitions agree within about 15 percent, and the widest spread is in the cells with long whiskers in the charts (httplib cache miss at 50 and 200 connections, epoll cache hit at 200). Treat differences under about 15 percent as noise.
- **The mock provider has no delay.** This measures the gateway itself. A real model call takes hundreds of milliseconds to seconds and would hide the difference between engines. On epoll with 50 connections or fewer, p99 stayed around 1 ms or below, so the gateway itself is not the slow part.
- **One prompt shape.** Real prompts are larger, so parsing and hashing cost more; the semantic cache and safety filters were off, as in `config/bench.example.json`.
- **One machine, one run.** Earlier runs recorded in `docs/engine-comparison.md` and the README (about 129,000 req/s) used other settings and a different moment on the same machine, so the numbers differ in detail but not in shape.
- **Nothing here was tested over a real network.** Everything goes through the loopback interface.
