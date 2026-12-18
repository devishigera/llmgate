# Design note: LLMGate

*Status: accepted, implemented (v0.8.0). Audience: an engineer who has not seen the code.
For the structure of the system see [architecture.md](architecture.md); this note explains **why** it looks like that.*

## 1. Problem

Teams that use language models end up writing the same glue in every application: which key may call, how
often, how much it may spend, what to do when the provider is slow or down, whether personal data is leaving the
building, and whether an answer to the same question was already paid for. Written per application, that glue is
inconsistent and nobody can see the whole picture.

**LLMGate is one small service that does this once**, in front of one or more model providers, behind one HTTP API.

### Goals

* One API (`POST /v1/chat`) regardless of the provider behind it.
* Per-key authentication, rate limits and daily token budgets.
* Survive provider failure without the caller noticing, and say clearly when it happened.
* Keep personal data and obvious prompt-injection attempts under control.
* Save cost and latency by reusing answers, including answers to *rephrased* questions.
* Be observable (metrics, structured logs, SLOs) and deployable with a safe release process.
* **Be understandable end to end.** This is also a learning project, so every layer is written and tested here
  instead of imported.

### Non-goals

* Hosting models, or being a general API gateway (routing arbitrary traffic, transforming bodies).
* TLS termination, user management, billing. These belong to the ingress and to other systems.
* A shared cache or exact global rate limits across replicas (see decision 3).
* Winning benchmarks. Numbers are measured to understand trade-offs, not to claim records.

### Constraints

Free and local: no cloud account, a MacBook Air M2 for development and a small Ubuntu ARM64 VM (2 to 4 vCPUs,
under 4 GB RAM) for Linux-only work. Models run through Ollama on the Mac. This shaped several decisions below
(for example a local `kind` cluster instead of a cloud one).

## 2. Decisions

Each decision lists the options that were considered, what was chosen, what it costs, and when to revisit it.

### Decision 1: Plain C++17 with few dependencies

| Option | For | Against |
|---|---|---|
| **C++17 + a handful of libraries** (cpp-httplib, nlohmann/json, OpenSSL for SHA-256, GoogleTest) | Predictable latency and memory, small static footprint, every layer visible | More code to write and to get wrong; memory-safety is on us |
| Go or Rust | Safer or easier concurrency | Hides some of the systems detail the project is meant to teach |
| Python (FastAPI) | Fastest to write | Slower, and the gateway would be mostly framework code |

**Chosen:** C++17. **Cost:** bugs that a safer language prevents. **Mitigation:** AddressSanitizer, UBSan and
ThreadSanitizer run the full suite on every pull request, clang-tidy treats warnings as errors, and the test suite
grew to 726 tests. **Revisit if** the service had to be maintained by a team without C++ experience.

### Decision 2: Two HTTP engines behind one interface

| Option | For | Against |
|---|---|---|
| cpp-httplib only | Well tested, portable, minimal code | One thread per connection: unfair under many connections |
| **Own epoll engine + httplib** | Fair under load; idle connections are nearly free | More code and risk (own HTTP parser); Linux only |
| Another library (Boost.Asio, etc.) | Mature event loop | Large dependency, less to learn |

**Chosen:** both, selected with `server.backend`; handlers cannot tell which runs. httplib stays the default
(runs on macOS, widest HTTP support); epoll is recommended on Linux for many clients.

**Evidence** ([engine-comparison.md](engine-comparison.md), 2 vCPUs, cache-hit workload): at 10 connections httplib
was faster (134k vs 79k requests/s) because epoll pays a hand-off to a worker; from 50 connections epoll was faster
(+21%, +62% at 200), and at 1000 connections httplib's p99 was 801 ms with 92 timeouts against 12.8 ms and no errors for epoll.
The difference is **fairness**, not raw speed.

**Cost:** a parser to maintain (covered by its own tests and the sanitizers); no chunked request bodies.
**Note:** epoll fixes the cost of *connections*, not of *slow handlers*; `worker_threads` must be sized for the
number of simultaneous provider calls. **Revisit if** HTTP/2 or request streaming became a requirement.

### Decision 3: Rate limits and budgets live in each pod

| Option | For | Against |
|---|---|---|
| **A. Shared store (Redis)** | Exact limits and budgets for any number of pods | New component, a network round trip per request, a policy for when it is down |
| B. Consistent hashing at the ingress | No new infrastructure | Exact only while the pod set is stable |
| C. Divide the limit by the pod count | Trivial | Wrong whenever the pod count changes |
| **D. Accept it and document it** | Nothing to build | Quotas silently scale with replicas |

**Chosen:** D for now, with the effect **measured** rather than assumed ([design-rate-limits.md](design-rate-limits.md)):
with a limit of "burst 10", 1, 2 and 3 pods let 10, 20 and 30 requests through. **Why accept it:** this is a learning
project with one demo cluster, and the limitation is honest, visible and documented. **Cost:** a real deployment would
overspend. **Revisit when** the gateway runs more than one replica for real users: use A, because it fixes the daily
budget as well, and fall back to the in-memory limiter if the store is unreachable (a looser limit is better than none).

### Decision 4: Failure handling = per-provider breaker + retries + failover

| Option | For | Against |
|---|---|---|
| Retry only | Simple | A dead provider makes every request wait for all retries |
| **Retry with backoff and jitter, one circuit breaker per provider, then fail over in priority order** | Fast failure for a known-bad provider, no thundering herd, caller usually sees nothing | More states to test |
| One global breaker | Simpler | One bad provider would shut off a healthy one |

**Chosen:** the third. A breaker opens after N failures in a row, waits out a cool-down, then lets a few trial calls
through (closed, open, half-open). The router tries providers by priority and records which one answered.

**Trade-off: failover can hide problems.** A backup (a mock, in the default setup) answering instead of the real
model is *correct* behaviour and also a risk: during the first live evaluation every answer came from the backup
because Ollama had been stopped, and the scores looked wrong without saying why. The response and logs therefore
carry the provider name, there is a failover counter, and the evaluation tool reports "answered by backup".
**Revisit** to add an option that makes the evaluation tool fail when an answer comes from an unexpected provider.

### Decision 5: Budgets are persisted with a write-ahead log

| Option | For | Against |
|---|---|---|
| In memory only | Trivial | A restart resets every allowance |
| SQLite or an embedded database | Mature, queryable | A dependency, and far more than a counter needs |
| **Append-only log + snapshot** | Tiny, fast, crash-safe by construction | Our own file format to get right |
| Redis | Shared across pods | See decision 3 |

**Chosen:** an append-only log. Each record has a sequence number, a length and a CRC-32; replay stops at the first
record that does not check out and trims the file back, so a crash in the middle of a write is harmless. A snapshot
written on clean shutdown makes the next start instant. How hard the log tries to reach the disk (every record, every
100 ms, or leave it to the OS) is a setting, because that is a real trade-off between durability and speed.
**Cost:** the CRC detects damage, not tampering. **Revisit with** decision 3: a shared store replaces the file.

### Decision 6: A hand-written safety filter, honest about its limits

| Option | For | Against |
|---|---|---|
| `std::regex` | Short to write | Slow, can backtrack badly on hostile input, hard to reason about |
| **Hand-written scanners** | Linear time, exact rules (for example a card number must pass the Luhn check) | More code and tests |
| A model-based classifier | Catches paraphrases | Another model to run, slow, hard to explain |

**Chosen:** scanners for emails, phone numbers, card numbers, US social security numbers and secrets (cloud keys,
API tokens), plus four named injection rules. Redaction happens **before** budgets, caches and providers, so personal
data is never embedded, cached or sent on. The filter never logs the text, only counts and rule names.
**Limit, stated plainly:** these are heuristics. They reduce risk and cannot catch every wording; the three modes
(off, redact or flag, block) let an operator choose how strict to be. **Revisit** if a classifier became affordable
as an additional layer, not a replacement.

### Decision 7: A semantic cache that is conservative by design

The idea: embed the question, find the nearest earlier question, reuse its answer if it is similar enough.
The risk is a **wrong answer served confidently** ("capital of France" and "capital of Spain" are close in meaning
space). Most choices below reduce that risk.

| Question | Options | Chosen and why |
|---|---|---|
| Which embedding model? | Hash-based features; a hosted API; a local model | **Ollama `nomic-embed-text`** (local, free, real meaning). A hashing embedder remains for tests and as a no-dependency baseline; it only understands shared words. |
| What may share an answer? | Everything; same model; same team and settings | **Same team, model, `max_tokens` and system message.** One team can never receive another team's answer. |
| Which requests? | All; single questions only | **Single question only** (optional system message plus one user message). A reply in a conversation depends on the whole history, which "similar" cannot judge. Conversations still use the exact cache. |
| Before or after safety? | | **After**, so redacted text is what gets embedded and stored. |
| If the embedding model fails? | Fail the request; ignore | **Ignore, and rest for 30 s.** The cache is an optimisation and must never break a request; the pause stops a dead model costing a timeout per request. |
| Search method | Brute force; LSH; HNSW | **Brute force by default; HNSW as an option.** See below. |
| Threshold | One fixed number | **Configurable, default 0.92**; 0.9 in the live test separated the France paraphrases (hit) from Spain (miss). Must be tuned on real questions. |

**Brute force vs HNSW** ([vector-index.md](vector-index.md)): brute force is exact and, per team, a few thousand
questions take well under a millisecond, so it is the default. HNSW was built because it is the standard answer at
scale and the trade-off is worth understanding: on 20 000 vectors of 128 numbers (MacBook Air M2, Debug build) it was
about **32x faster at the default setting with 100% recall@10**, but building the graph took about 18 s against 55 ms,
and on pure random noise recall fell to about 53%. LSH (locality-sensitive hashing) was not built: HNSW is the more widely used
method, and a comparison of the two would be a good follow-up. **Cost:** an approximate index can miss the true best match, which costs a cache hit, never a wrong
answer (the threshold still has to be met).

**What the first live run taught:** the first embedding call after Ollama has been idle took 6.3 s (the model
loads), and the original 3 s timeout turned that into a silent "skipped". The fix was visibility (a log line with the
reason and a separate `error` metric) and a longer default timeout (10 s), not a retry loop.

### Decision 8: Local Kubernetes, with real delivery tooling

| Option | For | Against |
|---|---|---|
| Deploy by hand with `kubectl apply` | Simple | No history, no safety net |
| **Helm chart + Argo CD + Argo Rollouts canary + signed images, on a local `kind` cluster built by Terraform** | The same pieces a production setup uses; free | A local cluster is not a cloud (no real load balancer, no real autoscaling) |
| A managed cloud cluster | Realistic | Needs an account and money |

**Chosen:** the second. A release moves 25%, then 50%, then 100% of pods, and an analysis compares the 5xx ratio of the
**new pods only** against a threshold; a bad release (tested with a provider pointed at a dead address) is aborted and
the old pods keep serving. Images are built for amd64 and arm64, scanned with Trivy and signed with cosign.
**Limits:** the canary needs traffic to judge (a load generator provides it); with no traffic the check passes by default.

### Decision 9: Observability with rules about what may be recorded

* **Metrics** are Prometheus counters and histograms. Label values come **only from fixed sets** (for example
  `result="hit|miss|error|skipped"`, the status class, the provider name from config). Never a key, a team input or
  any request text, so the number of series cannot explode and nothing sensitive leaks into metrics.
* **Logs** are one JSON line per request with a request ID, team, status, latency, provider and flags. They never
  contain a prompt, an answer, a key or a matched piece of personal data (only counts).
* **SLOs** ([slo.md](slo.md)): 99.5% of requests without a 5xx and 95% within 5 s over 30 days, with burn-rate alerts
  (fast and slow) instead of paging on single errors. A request that failed over and succeeded is *not* a failure.

## 3. Cross-cutting principles

1. **Optional features fail safe.** Safety and the semantic cache are off by default and can never make a request fail.
2. **Say when something degrades.** Failover, embedding failures and skipped cache lookups each have a log line or metric.
3. **Measure, then claim.** Every performance statement in the docs comes from a script in `tools/` or a tool in the
   repository, with the machine, the build type and the caveats written next to the numbers.
4. **Secrets stay out.** Config files hold key *hashes*; provider secrets come from environment variables; the
   evaluation tool reads its key from the environment, never the command line; Terraform state and kubeconfigs are
   not committed.
5. **Small steps, each tested.** One branch per task, a pull request with tests, static analysis and sanitizers
   before a merge, and a tag at the end of each phase.

## 4. What went wrong and what it taught

| What happened | What it showed | What changed |
|---|---|---|
| First live evaluation: every answer came from the backup | Failover can hide an outage | The provider is reported everywhere; the evaluation report names it |
| First semantic-cache run cached nothing | A cold model exceeded a too-short timeout, and the failure was silent | A reason in the log, an `error` metric, a 10 s default |
| The same benchmark ran about 9x slower in the default build than in a Release build | The default build type here is Debug | Docs state the build type next to every number |
| A clang-tidy error (`bugprone-branch-clone`) failed a pull request | Warnings as errors catch real style rot early | The code was restructured, and the rule stayed on |

## 5. Known limits and what comes next

* Rate limits and budgets are per pod (decision 3); the next step for real use is a shared store.
* Caches, including the semantic one, are lost on restart and are not shared between replicas.
* The semantic cache trusts its embedding model and a hand-tuned threshold; a small labelled set of
  "same question / different question" pairs would let the threshold be chosen by measurement.
* Only Ollama and a mock are implemented as providers. The provider interface is ready for hosted APIs
  (the main addition would be secret handling and a streaming adapter per vendor).
* A request's safety result is heuristic. Treat it as one layer in a defence, not the defence.
* The evaluation tool compares models by rule-based checks; a "model as judge" scorer is not built.
