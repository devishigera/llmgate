# Architecture

This page explains how LLMGate is put together: what the parts are, how one request travels through them,
what happens when things fail, and how the gateway is built, shipped and watched. The diagrams are
[Mermaid](https://mermaid.js.org/), which GitHub draws for you.

Contents: [1. The big picture](#1-the-big-picture) · [2. The parts](#2-the-parts) ·
[3. One request, step by step](#3-one-request-step-by-step) · [4. When a provider fails](#4-when-a-provider-fails) ·
[5. State and persistence](#5-state-and-persistence) · [6. Threads and shutdown](#6-threads-and-shutdown) ·
[7. Build, ship and run](#7-build-ship-and-run) · [8. Failure modes](#8-failure-modes) ·
[9. Decisions and limits](#9-decisions-and-limits)

## 1. The big picture

LLMGate is one C++17 program that sits between your applications and one or more language-model providers.
Applications talk to it with a single, simple HTTP API; it takes care of who may call, how much, how safely,
how often to reuse an answer, and what to do when a provider breaks.

```mermaid
flowchart LR
    subgraph Clients
        A1["Application or AI agent"]
        A2["llmgate_eval tool"]
    end

    subgraph GW["LLMGate (one process)"]
        direction TB
        S["HTTP server"]
        P["Request pipeline:<br/>auth, limits, safety, caches"]
        R["Provider router:<br/>breakers, retries, failover"]
        S --> P --> R
    end

    subgraph Providers
        O["Ollama (local model)"]
        M["Mock provider (backup)"]
    end

    EM["Ollama embedding model<br/>(semantic cache only)"]
    D[("Budget log on disk<br/>(WAL + snapshot)")]
    PR["Prometheus"] --> G["Grafana"]

    A1 -->|"POST /v1/chat"| S
    A2 -->|"POST /v1/chat"| S
    R --> O
    R --> M
    P -.-> EM
    P --> D
    PR -->|"GET /metrics"| S
```

The other endpoints are `GET /health` (is the process alive?), `GET /metrics` (counters and latency histograms
in Prometheus format) and `GET /v1/usage` (how many tokens this key has used today).

## 2. The parts

Everything is built once, from the configuration file, by the `App` class (`src/app/app.cpp`). Both `main()`
and the integration tests use `App`, so what the tests exercise is what runs in production.

```mermaid
flowchart TB
    CFG["Config<br/>(JSON file, validated at start)"] --> APP["App<br/>builds and connects everything"]

    subgraph Edge["Edge"]
        SRV["HttpServer<br/>epoll or cpp-httplib"]
        RT["Router<br/>/health /metrics /v1/chat /v1/usage"]
    end

    subgraph Handlers["Handlers"]
        CH["ChatHandler<br/>the request pipeline"]
        UH["UsageHandler"]
    end

    subgraph Guards["Guards"]
        KS["KeyStore<br/>SHA-256 of keys"]
        TB["RateLimiter<br/>token bucket per key"]
        SF["Safety filter<br/>PII and injection"]
        BT["BudgetTracker<br/>daily tokens per key"]
    end

    subgraph Caches["Caches"]
        LRU["ChatCache<br/>exact match, LRU + TTL"]
        SC["SemanticCache<br/>similar-meaning match"]
    end

    subgraph Vec["Vector search"]
        EMB["Embedder<br/>Ollama or hashing"]
        IDX["VectorIndex<br/>brute force or HNSW"]
    end

    subgraph Prov["Providers"]
        PR["ProviderRouter"]
        CB["CircuitBreaker<br/>one per provider"]
        RP["Retry policy<br/>backoff + jitter"]
        OL["OllamaProvider"]
        MK["MockProvider"]
    end

    subgraph Obs["Observability"]
        MET["GatewayMetrics<br/>Prometheus text"]
        LOG["Logger<br/>JSON lines"]
    end

    WAL[("WriteAheadLog")]

    APP --> SRV
    SRV --> RT
    RT --> CH
    RT --> UH
    CH --> KS
    CH --> TB
    CH --> SF
    CH --> BT
    CH --> LRU
    CH --> SC
    CH --> PR
    SC --> EMB
    SC --> IDX
    PR --> CB
    PR --> RP
    PR --> OL
    PR --> MK
    BT --> WAL
    CH --> MET
    CH --> LOG
    UH --> BT
```

| Part | Source | What it does |
|---|---|---|
| Server | `src/server/` | Accepts connections and parses HTTP. Two interchangeable engines: **epoll** (Linux, event-driven, worker pool) and **cpp-httplib** (portable). Chosen by `server.backend`. |
| `KeyStore` | `src/auth/` | Looks up the SHA-256 of the presented key (constant-time compare). Config files only ever hold hashes. |
| `RateLimiter` | `src/limiter/` | One **token bucket** per key: holds up to *burst* tokens, refills *per_second*. |
| Safety filter | `src/safety/` | Hand-written scanners for emails, phones, cards, SSNs and secrets, plus four prompt-injection rules. |
| `BudgetTracker` | `src/budget/` | Daily token allowance per key, persisted through a write-ahead log. |
| `ChatCache` | `include/llmgate/cache/lru_cache.h` | Exact-match LRU cache with TTL. Key = hash of team, model, messages and `max_tokens`. |
| `SemanticCache` | `src/cache/`, `src/semantic/` | Reuses an answer for a question that *means* the same. See [semantic-cache.md](semantic-cache.md) and [vector-index.md](vector-index.md). |
| `ProviderRouter` | `src/provider/` | Tries providers in priority order, each behind its own circuit breaker, with retries and failover. |
| `GatewayMetrics`, `Logger` | `src/metrics/`, `src/util/` | Counters and histograms for Prometheus; one JSON log line per request (never the prompt text). |

The `llmgate_eval` tool (`src/eval/`, see [evaluation.md](evaluation.md)) and `llmgate_index_bench` are separate
programs that reuse the same library code.

## 3. One request, step by step

`POST /v1/chat` runs through `ChatHandler`. Each step can end the request early; the status code shows which.

```mermaid
flowchart TD
    IN(["POST /v1/chat"]) --> AUTH{"1. Known API key?"}
    AUTH -- "no" --> E401["401 unauthorized"]
    AUTH -- "yes" --> PARSE{"2. Body valid?"}
    PARSE -- "no" --> E400["400 bad_request"]
    PARSE -- "yes" --> RATE{"3. Token available?"}
    RATE -- "no" --> E429A["429 rate_limited<br/>+ Retry-After"]
    RATE -- "yes" --> SAFE{"3a. Safety filter"}
    SAFE -- "blocked" --> E400B["400 pii_detected or<br/>prompt_rejected"]
    SAFE -- "ok (redacted if enabled)" --> BUD{"3b. Daily budget left?"}
    BUD -- "no" --> E429B["429 budget_exceeded"]
    BUD -- "yes" --> EXACT{"4. Exact cache hit?"}
    EXACT -- "yes" --> HIT(["200 cached: true"])
    EXACT -- "no" --> SEM{"4b. Semantic cache hit?<br/>(if enabled and the request<br/>is a single question)"}
    SEM -- "yes" --> HIT
    SEM -- "no" --> CALL["5. Provider router<br/>(or SSE streaming)"]
    CALL -- "answer" --> DONE["6. Count tokens, update budget and WAL,<br/>store in both caches, metrics, log"]
    DONE --> OK(["200 JSON or event stream"])
    CALL -- "every provider failed" --> E50X["502 / 504<br/>provider_unavailable,<br/>provider_timeout, provider_error"]
```

Notes that are easy to miss:

* **Safety runs before the budget and the caches**, so personal data is replaced before it can be embedded,
  cached or sent to a provider. A request the filter blocks never reaches them.
* **The semantic cache never fails a request.** If the embedding model is down or slow, step 4b simply says
  "not found" and the request carries on (see [semantic-cache.md](semantic-cache.md)).
* **Streaming** requests follow the same steps. A cache hit is replayed as a stream; a fresh answer is streamed as
  it is generated and cached when it completes.
* The **log line** for each request carries a request ID, team, status, latency, provider and flags such as
  `cache_hit`, `semantic_hit` and `pii_found` (a count). It never contains the prompt or the answer.

## 4. When a provider fails

Every provider has its own **circuit breaker**: after too many failures in a row it stops sending requests for
a while instead of wasting every caller's time on a provider that is known to be down.

```mermaid
stateDiagram-v2
    [*] --> Closed
    Closed --> Open: failure_threshold failures in a row
    Open --> HalfOpen: cool-down over (checked on the next request)
    HalfOpen --> Closed: all trial calls succeed
    HalfOpen --> Open: any trial call fails
    note right of Open
        no calls reach the provider,
        the router uses the next one
    end note
```

What the router does for one request, with a failing primary and a working backup:

```mermaid
sequenceDiagram
    participant C as Client
    participant H as ChatHandler
    participant R as ProviderRouter
    participant A as local (Ollama)
    participant B as backup (mock)

    C->>H: POST /v1/chat
    H->>R: chat(request)
    R->>A: call (timeout)
    A--x R: error
    Note over R: wait with backoff + jitter, retry up to the limit
    R->>A: retry
    A--x R: error
    Note over R: record the failure, the breaker may open
    R->>B: call (failover)
    B-->>R: answer
    R-->>H: answer (provider = backup)
    H-->>C: 200 JSON
    Note over H,C: logged and counted: failovers_total goes up
```

The response and the log say which provider answered, so a silent failover is visible: the evaluation tool
reports "answered by backup" for exactly this reason. If every provider fails, the client gets `502` or `504`.

## 5. State and persistence

Almost everything is in memory and rebuilt on restart: the caches, the rate-limit buckets, the breakers. The
**daily token budgets** are the exception, because losing them would let a restart reset everyone's allowance.

```mermaid
flowchart LR
    ANS["Answer with token counts"] --> BT["BudgetTracker<br/>in-memory counters"]
    BT -->|"append one record"| WAL[("Write-ahead log<br/>CRC-checked lines")]
    BT -.->|"on shutdown"| SNAP[("Snapshot")]
    START(["Start-up"]) --> SNAP
    SNAP -->|"load"| REPLAY["Replay the log after the snapshot"]
    REPLAY --> BT
```

Each log record has a sequence number, a length and a CRC-32 checksum, so a record that was cut off by a crash
is noticed; replay stops at the first bad record and trims the file back to the last good one. How hard the log
works to reach the disk (fsync every record, every 100 ms, or never) is a setting. A **snapshot** written on clean
shutdown makes the next start instant.

## 6. Threads and shutdown

| | `epoll` engine (Linux) | `httplib` engine |
|---|---|---|
| Idea | One event loop watches all connections; parsed requests go to a **worker pool** | One thread per connection |
| Good at | Many idle or slow connections | Simplicity and portability (macOS) |
| Limits | `max_connections`, idle and request timeouts | Body size limit |

Both engines call the same `Router`, so handlers do not know which one is running. The measurements are in
[engine-comparison.md](engine-comparison.md).

Shared state is protected by small, local locks: the key store is read-only after start, each token bucket and
cache has its own mutex, and the semantic cache embeds text (the slow part) **without** holding its lock.
The ASan/UBSan and **TSan** jobs in CI run the whole suite to catch data races.

**Graceful shutdown.** On `SIGTERM` or `SIGINT` the server stops accepting new connections, running requests get
`shutdown_seconds` (default 10) to finish, the budget log is flushed and a snapshot is written, then the process
exits. If requests are still running after the deadline, the process is forced out. Kubernetes relies on this
(`terminationGracePeriodSeconds`).

## 7. Build, ship and run

```mermaid
flowchart LR
    DEV["Developer<br/>feature branch"] --> PR["Pull request"]
    PR --> CI

    subgraph CI["GitHub Actions on every PR"]
        direction TB
        T["Build and test"]
        TI["clang-tidy"]
        SAN["ASan + UBSan, TSan"]
        DI["Docker image smoke test<br/>+ Trivy scan"]
    end

    CI -->|"merge to main"| IMG["Build amd64 + arm64 images"]
    IMG --> SIGN["Publish and sign<br/>(cosign)"]
    SIGN --> REG[("ghcr.io registry")]
    REG --> ARGO["Argo CD<br/>watches the Git repo"]
    ARGO --> ROLL["Argo Rollouts<br/>canary 25% then 50% then 100%"]
    ROLL --> K8S["Kubernetes pods<br/>probes + graceful stop"]
    PROM["Prometheus"] -->|"error rate of the new pods"| ROLL
    K8S --> PROM
    PROM --> GRAF["Grafana dashboards + alerts"]
    TF["Terraform"] -->|"creates"| CL["kind cluster"]
    CL --- K8S
```

* **Image.** A multi-stage Dockerfile compiles in a build stage; the final stage is minimal and runs as a
  non-root user. See [docker.md](docker.md).
* **CI.** Tests, static analysis, sanitizers and an image smoke test on every pull request; the multi-arch build
  and signing only on `main`. See [ci.md](ci.md) and [signing.md](signing.md).
* **Cluster.** The Helm chart (`deploy/helm/llmgate`) renders the Rollout, Service, ConfigMap and Secret, with
  liveness and readiness probes on `/health`. Terraform builds a local kind cluster. See [helm.md](helm.md),
  [kubernetes.md](kubernetes.md) and [terraform.md](terraform.md).
* **Release.** Argo CD applies the chart; Argo Rollouts shifts traffic in steps and compares the 5xx ratio of the
  new pods with a threshold. A bad release is aborted and removed automatically while the old pods keep serving.
  See [argocd.md](argocd.md) and [rollouts.md](rollouts.md).
* **Watching it.** Prometheus scrapes `/metrics`; Grafana shows request rate, errors, latency percentiles, cache
  hit rate and spend per team. Targets and alerts are in [slo.md](slo.md) and [monitoring.md](monitoring.md);
  the failure drills are in [chaos.md](chaos.md).

## 8. Failure modes

| What breaks | What the client sees | What the gateway does |
|---|---|---|
| A provider is slow or errors | Normally nothing, maybe a slower answer | Retry with backoff and jitter, trip that provider's breaker, fail over to the next provider |
| Every provider is down | `502` / `504` with an error code | Breakers stay open; metrics and logs show it; `/health` still answers (the process is alive) |
| Embedding model is down or slow | Nothing (a cache miss) | Skip the semantic cache for 30 s, log `semantic_embed_failed`, count `result="error"` |
| Too many requests from one key | `429 rate_limited` + `Retry-After` | Token bucket refuses the request; other keys are unaffected |
| Daily token budget used up | `429 budget_exceeded` | Refuse until the next day; the counter survives restarts |
| Request contains personal data | Same answer, with `[EMAIL]` etc. in the prompt, or `400 pii_detected` | Redact (or block, by setting); log only the count |
| Process crashes mid-write | Nothing after restart | Budget log replay stops at the last good record and trims the file |
| Pod is killed (deploy, scale-down) | In-flight requests finish if they can | `SIGTERM` starts a graceful stop; the Service stops sending new traffic |
| A bad release is rolled out | At most the canary share of traffic sees errors, briefly | The rollout analysis aborts it and removes the new pods |

## 9. Decisions and limits

* **Plain C++17, few dependencies** (cpp-httplib, nlohmann/json, OpenSSL for SHA-256, GoogleTest). The point is
  to understand every layer: HTTP parsing, token buckets, breakers, the log and the vector index are written here.
* **Everything optional is off by default** (safety, semantic cache), and optional parts never make a request fail.
* **Rate limits are per pod, in memory.** With several replicas a key can use up to replicas x its limit. A shared
  store (for example Redis) or consistent hashing would fix it; the trade-off is discussed in
  [design-rate-limits.md](design-rate-limits.md).
* **Caches are per process and lost on restart.** Good enough for a gateway whose cache is an optimization, not a
  source of truth.
* **The safety filter is heuristic.** It lowers risk; it cannot catch every wording. See [safety.md](safety.md).
* **The semantic cache trusts its embedding model.** The threshold must be tuned on real questions; see
  [semantic-cache.md](semantic-cache.md).
* **Not built (on purpose):** hosted-provider adapters (an interface is ready), TLS termination (done by the
  ingress or load balancer), horizontal autoscaling, and a shared cache across replicas.
