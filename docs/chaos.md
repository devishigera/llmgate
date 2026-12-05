# Chaos test: breaking things on purpose

A gateway is only trustworthy if you have seen it survive failures. `tools/chaos.sh` starts a gateway, breaks its
provider in three ways and floods it, while you watch the dashboard.

## What it starts

- `tools/fake_ollama.py`: a small fake Ollama (the **primary** provider). It can be told to answer normally, answer slowly,
  fail, or it can be killed, which a real Ollama cannot do on command.
- A gateway with two providers: `primary` (the fake, priority 1) and `backup` (the built-in mock, priority 2),
  and two teams: `main` (generous limits) and `flood` (10 requests burst, 5 per second, 300 tokens a day).

Everything is local and temporary. Nothing is written into the repo.

## Run it

1. Stop any other gateway that listens on port 9000 (Prometheus reads port 9000, see `monitoring/prometheus.yml`).
2. Start the monitoring stack (see `docs/monitoring.md`) and open the dashboard at http://localhost:3000.
3. Run, from the repo root:

```
tools/chaos.sh ./build-macos/llmgate
```

(use your own path to the built `llmgate`). It needs `bash`, `curl` and `python3`. The script waits for **Enter** at each
screenshot point; `AUTO=1` skips the waiting. `GW_PORT` and `FAKE_PORT` change the ports.

## What happens, and what you should see

| Step | What the script does | Output | Dashboard |
|---|---|---|---|
| 1. Baseline | 15 normal requests | all `200 answered by primary` | steady 200s, both breakers **closed** |
| 2. Kill the provider | stops the fake: the primary now refuses connections. 20 requests follow | all `200 answered by backup`; `failovers_total` and `provider_errors_total{primary}` about 5; breaker `primary` = 1 | breaker **primary OPEN** (red), failovers and provider errors rise, **no 5xx**: users do not notice |
| 2b. Recovery | restarts the fake, waits 22 s (the breaker cool-down is 20 s), sends 10 requests | `200 answered by primary` | breaker goes half-open, then **closed** |
| 3. Slow provider | the primary answers after 6 s; 10 requests at once | all `200`, each about 6 s | latency p95/p99 jump to about 6 s; error rate stays 0% |
| 4. Flood | team `flood` sends 300 requests, 30 at a time, then 10 more | about 14 `200`, about 286 `429`; later `429 budget` | "Refused requests" shows rate-limited, then budget exceeded |
| | meanwhile team `main` | still `200` | other teams are unaffected |

## Screenshots

Take two (on a Mac: Cmd+Shift+4, then drag over the dashboard) and save them in `docs/img/`:

- `chaos-breaker.png`: at the pause after step 2 (breaker OPEN, failovers, requests still 200)
- `chaos-latency.png`: at the pause after step 3 (latency jump, error rate 0%)

![Breaker open and failover](img/chaos-breaker.png)

![Slow provider](img/chaos-latency.png)

## What this proves

- **Failover works**: with the primary dead, no request failed.
- **The breaker protects the system**: after 5 failures it stops calling the dead provider, so requests do not wait on it, and
  it recovers by itself when the provider returns.
- **Slow is not broken**: latency rises but nothing fails; this is what the latency SLO (docs/slo.md) measures.
- **Quotas isolate teams**: one team flooding the gateway gets 429s while others are served.

## Limits

- The SLO alerts use long windows (1 hour and 6 hours), so this short run changes the dashboard but will not make
  them fire. Their logic is covered by the unit tests in `monitoring/rules/`. `LLMGateProviderBreakerOpen` needs the breaker
  open for 2 minutes, which a long enough step 2 can show.
- The server handles a limited number of connections at once, so in step 3 a few requests may wait twice as long.
