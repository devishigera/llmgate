# Benchmarks: threaded (httplib) vs epoll server engine

LLMGate has two HTTP engines, chosen with `"server": {"backend": "httplib" | "epoll"}`:

- **httplib** - a fixed pool of threads; each connection that is being served occupies a thread.
- **epoll** - one event-loop thread owns every socket (non-blocking); a worker pool only runs the request handlers.

This page records how they compare and what each costs.

## How it was measured

- Script: `tools/compare_engines.sh` (runs `wrk` for 15 s per point, `LLMGATE_LOG_LEVEL=off`, Release build).
- Machine: Ubuntu 24.04 ARM64 VM, **2 vCPUs**. `wrk` runs on the same VM, so it competes with the server for CPU.
- Workload: `POST /v1/chat`, mock provider, every request a cache hit. The handler does almost no work, so this measures the **server engine**, not a model.
- epoll used 8 worker threads. One run per point (no repeats).

## Results

| engine | connections | requests/sec | p50 | p99 | max | errors |
|---|---|---|---|---|---|---|
| httplib | 10 | 134,277 | 57 us | 2.40 ms | 8.55 ms | none |
| httplib | 50 | 121,999 | 93 us | 37.73 ms | 128.50 ms | none |
| httplib | 200 | 110,602 | 113 us | 178.39 ms | 385.81 ms | none |
| httplib | 1000 | 116,831 | 99 us | 801.05 ms | 1.57 s | 92 read timeouts |
| epoll | 10 | 78,835 | 117 us | 0.26 ms | 7.01 ms | none |
| epoll | 50 | 148,233 | 313 us | 0.65 ms | 2.62 ms | none |
| epoll | 200 | 179,227 | 1.03 ms | 2.54 ms | 4.58 ms | none |
| epoll | 1000 | 165,739 | 5.48 ms | 12.78 ms | 93.49 ms | none |

## What the numbers show

1. **At 10 connections httplib is faster** (134k vs 79k req/s). Each epoll request is handed from the event loop to a worker and back (a queue plus an eventfd wake-up), which costs extra context switches. With few connections nothing is saved to pay for that.
2. **From 50 connections up, epoll is faster**: +21% at 50, +62% at 200, +42% at 1000.
3. **The tail latency gap is the big difference.** At 1000 connections httplib's p99 is 801 ms (max 1.57 s) and 92 requests timed out; epoll's p99 is 12.8 ms with no errors. httplib's median stays tiny (99 us) while its p99 explodes: some connections are served immediately and others wait a long time. That is unfair scheduling, which is what a connection-per-thread design does when connections outnumber threads. epoll serves all connections in turn.
4. httplib's throughput barely falls as connections grow, so it is not "slow"; it is *unfair* under load.

## Trade-offs

| | httplib (threaded) | epoll |
|---|---|---|
| Few connections | faster | slightly slower (hand-off cost) |
| Many connections | long tail latency, timeouts | steady, low tail latency |
| Idle keep-alive connections | each holds a thread | cost almost nothing (a small struct) |
| Slow clients (slowloris) | can tie up threads | idle/request timeouts, no thread held |
| Code | a well-tested library | our own HTTP parser and state machine (more code, more risk; covered by 84 tests incl. sanitizers) |
| Portability | Linux and macOS | Linux only (epoll); macOS falls back to httplib |
| HTTP features | broader | what we implemented: no chunked request bodies (501), one request at a time per connection |

**An important limit of epoll here:** it fixes the cost of *connections*, not of *slow handlers*. Handlers still run on the worker pool (`worker_threads`, default 64). Only that many requests can be waiting on a model at once; extra requests queue. So `worker_threads` must be sized for how many provider calls you want in flight, not for how many clients are connected.

## Caveats

- 2 vCPUs with the load generator on the same machine: absolute numbers are not meaningful, the *shape* is. Both engines' numbers include `wrk` using CPU.
- One 15 s run per point. The epoll 10-connection result (79k) is the least certain, being lower than its own 50-connection result; repeat before drawing conclusions about small loads.
- Cache hits only. With real provider latency (hundreds of ms to seconds) the engines will differ far less in throughput; the difference that stays is how they treat many idle or slow connections.
- This does not replace a test against a real model.

## Recommendation

Keep `httplib` as the default (broadest HTTP support, runs on macOS). Use `epoll` on Linux when the gateway serves many concurrent clients or you care about tail latency, and size `worker_threads` for the number of simultaneous provider calls.

To reproduce: `cmake -B build-linux-release -DCMAKE_BUILD_TYPE=Release && cmake --build build-linux-release -j && tools/compare_engines.sh`.
