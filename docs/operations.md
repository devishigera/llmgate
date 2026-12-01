# Operating LLMGate (Phase 2 and 3)

This page covers what you need to run the gateway and read what it tells you.

## Endpoints

| Route | Auth | Purpose |
|---|---|---|
| `POST /v1/chat` | Bearer key | Send a chat request |
| `GET /v1/usage` | Bearer key | `{"used_today": N, "daily_budget": M}` for the calling key |
| `GET /health` | none | Liveness check |
| `GET /metrics` | none | Prometheus text format |

**`/metrics` and `/health` are unauthenticated.** Keep the gateway on a private network, or put a proxy in front that only lets your Prometheus server reach `/metrics`. Metric labels only ever contain config values (team names, provider names) and status codes, never keys or prompts.

## Request pipeline

auth (401) -> validate (400) -> rate limit (429 + `Retry-After`) -> daily budget (429 `budget_exceeded`, retry after UTC midnight) -> cache -> provider router.

The router tries providers in priority order. Each provider has its own circuit breaker, and transient failures are retried with exponential backoff and jitter. If a provider keeps failing, the next one is used (failover).

| Status | Meaning |
|---|---|
| 502 `provider_unavailable` | Every provider is down or its breaker is open |
| 502 `provider_error` | A provider returned a permanent error |
| 504 `provider_timeout` | The provider timed out |

Cache hits cost 0 tokens. Tokens are counted against the budget only after a provider succeeds. Budgets reset at UTC midnight and are in memory only until the write-ahead log arrives in Phase 3.

## Logging

One JSON object per line on **stdout**. Startup messages go to **stderr**.

Set the level with `LLMGATE_LOG_LEVEL`: `debug`, `info` (default), `warn`, `error` or `off`. Anything else exits with code 2.

Each `/v1/chat` request writes one line:

```json
{"ts":"2026-11-27T08:46:31.385Z","level":"info","msg":"request","request_id":"f65540aa87b06025","team":"claims-team","route":"/v1/chat","status":200,"latency_ms":3.733,"cache_hit":false,"provider":"mock"}
```

- `level` is `info` below 400, `warn` for 4xx and `error` for 5xx.
- `team` and `provider` are `null` when they do not apply (for example a wrong key).
- The same `request_id` is returned to the client in the `x-request-id` response header, so a user can quote it when reporting a problem.
- A failing provider call logs `provider_failed` with the provider name, `transient` and `timeout`. The error text is never logged.
- API keys, key hashes and prompts are never logged. `/health` and `/metrics` are not logged.

Useful one-liners:

```
./build-macos/llmgate --config config/ollama.local.json > gw.log
grep -c lg_live gw.log
```

The second command must print `0`.

## Metrics

| Metric | Labels |
|---|---|
| `llmgate_requests_total` | `status` |
| `llmgate_request_duration_seconds` | histogram |
| `llmgate_cache_hits_total`, `llmgate_cache_misses_total` | |
| `llmgate_rate_limited_total`, `llmgate_budget_rejected_total` | |
| `llmgate_provider_duration_seconds` | `provider` (histogram) |
| `llmgate_provider_errors_total` | `provider` |
| `llmgate_breaker_state` | `provider` (0 closed, 1 open, 2 half-open) |
| `llmgate_failovers_total` | |
| `llmgate_tokens_total` | `team` |

## Load testing

`tools/loadtest.sh` starts the server with `LLMGATE_LOG_LEVEL=off`, because writing a line per request at benchmark speed would distort the numbers.

## Server engines (Phase 3)

LLMGate has two HTTP engines. Choose one in the config; the handlers behind them are identical.

```json
"server": { "backend": "httplib", "worker_threads": 64, "max_connections": 10000,
            "idle_timeout_seconds": 30, "request_timeout_seconds": 10 }
```

| Setting | Default | Allowed | Meaning |
|---|---|---|---|
| `backend` | `httplib` | `httplib`, `epoll` | Which engine serves requests. |
| `worker_threads` | 64 | 1 to 4096 | epoll only: threads that run handlers (see below). |
| `max_connections` | 10000 | 1 to 1,000,000 | epoll only: connections beyond this are closed at once. |
| `idle_timeout_seconds` | 30 | 1 to 86400 | epoll only: a connection that waits between requests, or does not read our response, is closed. |
| `request_timeout_seconds` | 10 | 1 to 3600 | epoll only: a request must arrive completely within this long of its first byte (slow-client defence). Answered with 408. |

- **httplib**: a library thread pool; each served connection occupies a thread. Works on Linux and macOS. This is the default.
- **epoll**: our own event-driven server. One thread owns all sockets; `worker_threads` threads run the handlers. **Linux only**: `"backend": "epoll"` on macOS stops at startup with exit code 2.
- The startup log line `listening` shows which engine runs (`"backend"`).
- Measured difference: see `engine-comparison.md`. In short, epoll keeps tail latency low with many connections; httplib is slightly faster with very few.

epoll behaviour worth knowing:

- `worker_threads` is how many requests can be *inside a handler* at once, that is, waiting for a model. More requests wait in line. Size it for the number of simultaneous provider calls, not for the number of clients.
- A connection handles one request at a time; pipelined requests are answered in order.
- Strict HTTP parsing: malformed requests get 400, oversized headers 431, a long URL 414, a body over `max_body_bytes` 413 (as soon as the length is seen), chunked request bodies 501, other HTTP versions 505. Send a `Content-Length`.
- A client that never reads our response is dropped after `idle_timeout_seconds`.

## Graceful shutdown (Phase 3)

On `SIGTERM` or `SIGINT` (Ctrl+C), which is what Kubernetes sends:

1. The gateway logs `shutdown_started` and stops accepting new connections.
2. Requests already running, including streams, are allowed to finish. Their responses say `connection: close`.
3. The budget log is flushed and a final snapshot is written.
4. It logs `shutdown_complete` with `drain_ms` and exits with code **0**.

| Exit code | Meaning |
|---|---|
| 0 | Clean shutdown. |
| 1 | Requests did not finish in time (`shutdown_timeout` logged); the process was forced to exit. |
| 130 | A second signal arrived while draining (`shutdown_forced` logged). |

- `LLMGATE_SHUTDOWN_SECONDS` (default 10) is how long to wait for running requests. Set Kubernetes `terminationGracePeriodSeconds` a little higher than this.
- A long stream can use up the whole wait; it is then cut off when the deadline passes.
- With the httplib engine, an idle keep-alive connection can delay the drain by up to about 5 seconds. The epoll engine closes idle connections at once.

## Budget log (WAL) (Phase 3)

Without this, daily token budgets live in memory and reset on a crash. With the log enabled, every usage event is appended to a file before it is counted, and replayed at startup.

```json
"wal": { "path": "/var/lib/llmgate/budget.wal", "fsync": "interval",
         "fsync_interval_ms": 100, "snapshot_every_records": 1000 }
```

| Setting | Meaning |
|---|---|
| `path` | The log file (must be a regular file). The snapshot is `path + ".snapshot"`. Both are created with mode 0600. |
| `fsync` | `always` (safest, slowest), `interval` (default: flush every `fsync_interval_ms`), `never` (fastest, may lose recent events on power loss). |
| `snapshot_every_records` | After this many records the full state is written to the snapshot and the log is truncated. |

- **Crash recovery:** at startup the snapshot is loaded, then newer log records are replayed. Replay stops at the first damaged record (every record has a checksum) and drops the torn tail, which is what a crash in the middle of a write leaves. Nothing is counted twice.
- **Only today counts:** budgets reset at 00:00 UTC, so entries from earlier days are dropped.
- **Privacy:** the log holds the key's SHA-256 hash, never the key.
- **Disk errors do not stop serving.** A failed write is counted; the gauge `llmgate_budget_wal_errors` above zero means budgets might not survive a crash. Alert on it.
- On macOS, `fsync` does not guarantee data reaches the disk; verify durability on Linux.

## Streaming (Phase 3)

Add `"stream": true` to a `/v1/chat` request to receive the answer as Server-Sent Events while the model writes it.

```
curl -N -H 'Authorization: Bearer <key>' \
  -d '{"model":"llama3.2:1b","stream":true,"messages":[{"role":"user","content":"Hello"}]}' \
  http://127.0.0.1:8080/v1/chat
```

```
: stream

event: delta
data: {"content":"Hel"}

event: delta
data: {"content":"lo!"}

event: done
data: {"cached":false,"model":"llama3.2:1b","provider":"ollama","usage":{"completion_tokens":2,"prompt_tokens":8,"total_tokens":10}}
```

| Event | When | Data |
|---|---|---|
| `delta` | each piece of text | `{"content": "..."}` |
| `done` | the answer is complete | model, provider, usage, `cached` |
| `error` | the answer could not be completed | `{"error": {"code", "message"}}` |

Lines starting with `:` are comments (the first one makes the headers arrive at once); clients ignore them.

**What is an ordinary error and what is an `error` event**

- Problems found *before* the answer starts are normal HTTP errors with a JSON body: 401 (key), 400 (bad request), 429 (rate limit or budget).
- Once the `200` header has been sent the status cannot change. Every provider failure after that point, including "provider down" before the first word, arrives as an `event: error` with the codes `provider_unavailable`, `provider_error` or `provider_timeout`. Streaming clients must handle `error` events.

**Behaviour**

- **Retry and failover** work as usual until the first piece has been sent. After that a failure ends the stream with an `error` event: retrying would repeat text the client already has, and another provider would write a different answer.
- **Cache:** a finished stream is cached, and streamed and non-streamed requests share cache entries. A cache hit is replayed as one `delta` plus `done` with `"cached":true`. An unfinished stream is never cached.
- **Client disconnects:** the call to the model is abandoned, so no more tokens are generated. The tokens produced so far are still counted against the key's budget (estimated). The request is logged as status 499.
- **Timeouts:** `timeout_ms` of a provider is the longest the model may stay silent between two pieces, not the length of the whole answer.
- **Slow clients:** a client that reads slowly makes the gateway wait instead of buffering without limit; a client that stops reading is dropped (epoll: after `idle_timeout_seconds`).
- **Capacity:** with epoll, a stream occupies one worker thread for its whole length. Set `worker_threads` for the number of answers being written at once.
- **Proxies:** the response sets `cache-control: no-cache` and `x-accel-buffering: no`, so nginx does not hold the stream back. Other proxies may need buffering turned off.
- **HTTP/1.0 clients** get the stream without chunked framing and the connection closes at the end.

**Observability**

- The request log line is written when the stream *ends* and has extra fields: `"stream": true`, `"outcome"` (`complete`, `cancelled` or `error`), `"pieces"`, `"first_token_ms"`. The `status` is what the request counts as: 200, 499 (client left), 502 or 504.
- Metrics (in addition to the usual `llmgate_requests_total` by status):
  - `llmgate_streams_total{outcome}`: streams by how they ended.
  - `llmgate_stream_first_token_seconds`: time from the request to the first piece.
