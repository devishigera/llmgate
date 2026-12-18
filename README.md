# LLMGate

[![CI](https://github.com/devishigera/llmgate/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/devishigera/llmgate/actions/workflows/ci.yml)
[![Latest tag](https://img.shields.io/github/v/tag/devishigera/llmgate?label=release)](https://github.com/devishigera/llmgate/tags)
![C++17](https://img.shields.io/badge/C%2B%2B-17-blue)

**A small, fast, secure gateway that sits between applications (or AI agents) and language-model providers.**
It decides **who** may call a model, **how often**, **how much they can spend**, **what happens when a provider fails**,
and **what personal data is allowed to leave**, from one C++17 program with one HTTP API.

```mermaid
flowchart LR
    C["Applications<br/>and AI agents"] -->|"POST /v1/chat"| G
    subgraph G["LLMGate"]
        direction TB
        A["Auth, rate limit,<br/>daily budget"] --> S["Safety filter<br/>PII, injection"] --> K["Exact + semantic<br/>cache"] --> R["Router: breakers,<br/>retries, failover"]
    end
    R --> P1["Ollama"]
    R --> P2["Backup provider"]
    G -.->|"/metrics, logs"| O["Prometheus, Grafana"]
```

## What it does

| | |
|---|---|
| **Access control** | API keys stored only as SHA-256 hashes, compared in constant time; a token-bucket **rate limit** and a **daily token budget** per key (the budget survives crashes through a write-ahead log) |
| **Resilience** | A **circuit breaker** per provider, **retries** with backoff and jitter, per-call timeouts, **failover** to the next provider, graceful shutdown |
| **Caching** | An exact **LRU + TTL** cache, and a **semantic cache** that reuses the answer to a rephrased question (real embeddings through Ollama, brute-force or **HNSW** vector search) |
| **Safety** | **PII redaction** (emails, phones, cards, SSNs, secrets) and **prompt-injection** checks, before anything is cached or sent on |
| **Quality** | An **evaluation harness** (`llmgate_eval`) that scores models on a dataset and reports pass rate, latency and which provider answered |
| **Operations** | Prometheus metrics, structured JSON logs (never prompts), SLOs with burn-rate alerts, Grafana dashboard, chaos script |
| **Delivery** | Multi-stage non-root Docker image (amd64 + arm64), GitHub Actions with clang-tidy, **ASan/UBSan/TSan**, Trivy and cosign signing, Helm chart, Argo CD and an **Argo Rollouts canary** that rolls back by itself, Terraform for a local Kubernetes cluster |
| **Servers** | Two interchangeable engines: portable `cpp-httplib`, or an event-driven **epoll** server with a worker pool (Linux) |

Almost everything is written from scratch on purpose: HTTP parsing, token buckets, circuit breakers, the write-ahead log,
the PII scanners, the vector indexes. See [docs/design-note.md](docs/design-note.md) for why.

## Quick start

You need CMake, a C++17 compiler and OpenSSL. Dependencies (cpp-httplib, nlohmann/json, GoogleTest) are downloaded by CMake.

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./build/llmgate --config config/llmgate.example.json
```

On macOS add `-DOPENSSL_ROOT_DIR="$(brew --prefix openssl@3)"` to the first command.
The example config uses Ollama first and a built-in mock provider as the backup, so it works even if Ollama is not running.

In a second terminal (`lg_live_testkey` is the documented example key whose hash is in the example config):

```bash
curl -s localhost:8080/v1/chat \
  -H "Authorization: Bearer lg_live_testkey" \
  -H "Content-Type: application/json" \
  -d '{"model":"llama3.2:1b","messages":[{"role":"user","content":"What is a mutex?"}],"max_tokens":64}'
```

```json
{"cached":false,"content":"...","model":"llama3.2:1b","provider":"mock","usage":{"completion_tokens":6,"prompt_tokens":4,"total_tokens":10}}
```

`provider` says who answered (here the mock backup, because no Ollama is running). Other routes:

```bash
curl -s localhost:8080/health                      # {"status":"ok"}
curl -s localhost:8080/v1/usage -H "Authorization: Bearer lg_live_testkey"   # tokens used today and the daily budget
curl -s localhost:8080/metrics                     # Prometheus text format
```

To use a real model: `ollama pull llama3.2:1b`, run `ollama serve`, and ask again. The gateway never reads your provider
secrets from files: use environment variables. Generate your own keys and put **only their hashes** in your config.

| Error | Meaning |
|---|---|
| `400` | Bad request, or blocked by the safety filter (`pii_detected`, `prompt_rejected`) |
| `401` | Missing or unknown API key |
| `429` | Rate limit (with `Retry-After`) or daily budget (`budget_exceeded`) used up |
| `502` / `504` | Every provider failed, or the provider timed out |

Turn on the optional parts with the `safety` and `semantic_cache` blocks of the config:
[docs/safety.md](docs/safety.md), [docs/semantic-cache.md](docs/semantic-cache.md).

## Measured

Every number comes from a script or tool in this repository, with the machine and the caveats written next to it.

* **Throughput.** About **129,000 requests/s** on cache hits and 124,000 on cache misses with an instant mock provider
  (Ubuntu ARM64 VM, 4 vCPUs, wrk on the same machine): that measures the server, not a model. [docs/benchmarks.md](docs/benchmarks.md)
* **epoll vs threads.** At 1000 connections the thread-per-connection engine had a p99 of 801 ms and 92 timeouts; epoll
  had 12.8 ms and none. At 10 connections the threaded engine was faster. [docs/engine-comparison.md](docs/engine-comparison.md); full 48-run matrix with charts: [docs/benchmark-report.md](docs/benchmark-report.md)
* **Rate limits per pod.** With in-memory limits, 1, 2 and 3 pods let 10, 20 and 30 requests through the same limit.
  Measured, documented, with the options for fixing it. [docs/design-rate-limits.md](docs/design-rate-limits.md)
* **Vector search.** HNSW was about **32x faster** than brute force on 20,000 vectors with 100% recall@10 (and 53% on
  pure noise, where no index does well). [docs/vector-index.md](docs/vector-index.md)
* **Semantic cache, live.** With `nomic-embed-text` through Ollama, two rephrasings of "capital of France" were served from
  the cache while "capital of Spain" correctly was not. [docs/semantic-cache.md](docs/semantic-cache.md)
* **Canary rollback.** A release whose provider was dead was aborted by Argo Rollouts from the error rate of the new pods
  while the old pods kept serving. [docs/rollouts.md](docs/rollouts.md)

## Documentation

| Read this | To learn |
|---|---|
| [docs/architecture.md](docs/architecture.md) | The parts, the exact order of a request, failure behaviour, the delivery pipeline (with diagrams) |
| [docs/design-note.md](docs/design-note.md) | The problem, the options considered for each decision, the trade-offs, what went wrong |
| [docs/benchmark-report.md](docs/benchmark-report.md) | The final benchmark: both engines, cache hit and miss, 10 to 1000 connections, charts, limits |
| [docs/operations.md](docs/operations.md) | Running it: routes, logs, metrics, configuration |
| [docs/safety.md](docs/safety.md), [docs/semantic-cache.md](docs/semantic-cache.md), [docs/vector-index.md](docs/vector-index.md), [docs/evaluation.md](docs/evaluation.md) | The AI layer |
| [docs/slo.md](docs/slo.md), [docs/monitoring.md](docs/monitoring.md), [docs/chaos.md](docs/chaos.md) | Observability and reliability |
| [docs/docker.md](docs/docker.md), [docs/ci.md](docs/ci.md), [docs/signing.md](docs/signing.md), [docs/helm.md](docs/helm.md), [docs/kubernetes.md](docs/kubernetes.md), [docs/argocd.md](docs/argocd.md), [docs/rollouts.md](docs/rollouts.md), [docs/terraform.md](docs/terraform.md) | Build, ship and run |
| [docs/build-guide.md](docs/build-guide.md) | The long beginner-friendly guide the project was built from, with the roadmap |

## Repository layout

```
include/llmgate/   public headers, one folder per component
src/               implementations, main.cpp, the llmgate_eval and llmgate_index_bench tools
tests/             GoogleTest files (726 tests)
config/            example configs (keys are hashes only; *.local.json is git-ignored)
eval/datasets/     sample evaluation dataset
tools/             load test, chaos script, engine comparison, Kubernetes demos
deploy/helm/       Helm chart (Rollout, Service, ConfigMap, Secret)
argocd/ k8s/ k8s-monitoring/ monitoring/ terraform/   delivery, monitoring and infrastructure files
docs/              the pages listed above
Dockerfile  .github/workflows/ci.yml
```

## Developing

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
ctest --test-dir build --output-on-failure
```

The default build type is Debug, so benchmarks must use `-DCMAKE_BUILD_TYPE=Release`. Every change goes through a branch and a
pull request that must pass the build and tests, clang-tidy (warnings are errors), AddressSanitizer with UBSan, and
ThreadSanitizer. Releases are tags: `v0.1.0` (core) through `v0.8.0` (AI layer); `v1.0.0` marks the finished project.
The two Linux-only parts (the epoll server and its tests) are built on Ubuntu; see the build guide for the two-machine setup.

## Limits, stated plainly

* Rate limits, budgets and caches are **per process** (per pod). With several replicas, limits multiply. [design-note, decision 3](docs/design-note.md)
* The safety filter is heuristic: it lowers risk and cannot catch every wording.
* The semantic cache is only as good as its embedding model and a hand-tuned threshold.
* Providers: Ollama and a mock. The interface is ready for hosted APIs, which are not implemented.
* TLS is expected to be terminated in front of the gateway (ingress or load balancer).

## Status

Phases 1 to 9 of the [roadmap](docs/build-guide.md#13-build-roadmap-12-weeks) are done. Built by [Devishi Gera](https://github.com/devishigera).
