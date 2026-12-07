# Design note: rate limits and budgets are per pod

## The problem

LLMGate's rate limiter is a token bucket per API key, held **in the memory of one process**
(`RateLimiter` in `include/llmgate/limiter/token_bucket.h`, called once per request from `ChatHandler`).
On one machine that is exactly right. On Kubernetes the Deployment runs several pods, the Service spreads connections across them,
and every pod keeps its **own** buckets. A key limited to "burst 10, 1 request a second" is therefore limited to that **in each pod**.

## Measured on the kind cluster

`tools/k8s_ratelimit_demo.sh` sends 100 requests as fast as possible, from one client with one key (burst 10, 1 per second), to the Service:

| Pods | Allowed (200) | Refused (429) |
|---|---|---|
| 1 | 10 | 90 |
| 2 | 20 | 80 |
| 3 | 30 | 70 |

The effective limit is `burst x number of pods`. Scaling the Deployment up, which is meant to add capacity, quietly raises every customer's quota.
Autoscaling would make the quota change by itself, and the client cannot see it.

The Service picks a pod per **connection**, so the effect also depends on how the client connects: a client that keeps one connection open
talks to one pod and sees that pod's limit; a client that opens a new connection per request sees the sum.

## The same problem, with money attached

The **daily token budget** and its write-ahead log (`BudgetTracker`, `wal.h`) are also per pod. With `N` pods a team can spend up to `N x` its daily budget,
each pod's `/v1/usage` shows only its own share, and a pod that is replaced loses its log (the `emptyDir` volume in `k8s/deployment.yaml`).
A rate limit that is too generous is an annoyance; a budget that is too generous is a bill. Whatever fixes the first should fix the second.

## Options

| Option | How it works | Good | Bad |
|---|---|---|---|
| **A. Shared store (Redis)** | Buckets and budget counters live in Redis. Each request runs one atomic step there (a Lua script that refills, checks and takes a token, using Redis's own clock) | Exact limits and budgets for any number of pods. Survives pod replacement | One more thing to run and secure. Adds a network round trip (about a millisecond in a cluster) to every request. Needs a decision for when Redis is down |
| **B. Consistent hashing** | The ingress or load balancer hashes the API key (the `Authorization` header) so the **same key always reaches the same pod**; per-pod memory is then correct | No new infrastructure and no extra latency | Exact only while the set of pods is stable: when a pod is added or removed some keys move and their bucket starts full. One very busy key cannot be spread over several pods. Needs a load balancer that supports it |
| **C. Divide the limit** | Configure `limit / number of pods` in each pod | Trivial | Wrong whenever the pod count changes, and wrong when connections are spread unevenly |
| **D. Accept it** | Document it, set limits knowing the pod count | Nothing to build | The quota silently depends on scaling |

### Redis in more detail

The change would be small because there is a single call site. `RateLimiter` would become an interface with two implementations:
the current in-memory one (tests, one machine) and a Redis one. The request path stays: authenticate, **allow?**, budget check, cache, provider.

Design decisions to make:

- **If Redis is unreachable: fail open or fail closed?** Fail open (allow, and alert) keeps the gateway serving and risks overspending for a while.
  Fail closed (refuse) protects the budget and turns a Redis outage into a gateway outage. A reasonable middle: fall back to the per-pod in-memory limiter, which is
  still a real limit, just a looser one.
- **Latency.** One round trip per request. It can be cut by taking tokens from Redis **in batches** and spending them locally (slightly looser, much cheaper).
- **Clock.** Use Redis's time inside the script, so pods with slightly different clocks do not disagree.
- **Budget accounting.** Budgets are charged **after** the answer (the real token count is only known then), so use an atomic increment per team and day with an expiry,
  and keep the local WAL as a fallback record.

## Recommendation

For this project: **document the limitation (this note) and keep per-pod limits for now**, because the gateway is one component of a learning project and the demo above shows the effect honestly.
If it were deployed for real, **A (Redis)** is the right fix because it also fixes budgets; **B** is the cheaper fix when only rate limits matter and the ingress can hash.
Until then, set limits with the pod count in mind (option C by hand) and do not use the autoscaler on a deployment whose quotas matter.

## Reproduce

```
kubectl apply -f k8s/
kubectl rollout restart deployment/llmgate
tools/k8s_ratelimit_demo.sh
```
