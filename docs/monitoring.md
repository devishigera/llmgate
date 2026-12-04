# Monitoring: Prometheus and Grafana

LLMGate exposes its numbers at `GET /metrics` (no key needed, so keep it on a private network).
This folder runs a Prometheus that reads them every 5 seconds and a Grafana with a ready dashboard.

## Start it

1. Start the gateway on your machine (port 9000 in `prometheus.yml` (set with LLMGATE_PORT=9000); change the target there if yours differs).
2. Start the monitoring stack:

```
docker compose -f monitoring/docker-compose.yml up -d
```

3. Open Grafana at http://localhost:3000 (user `admin`, password `admin`; local use only).
   The dashboard **LLMGate overview** opens by itself. Prometheus is at http://localhost:9090.
   Under *Status > Targets* the job `llmgate` must say **UP**.

Stop it with `docker compose -f monitoring/docker-compose.yml down` (add `-v` to also delete the stored data).

The gateway must be reachable from the container: it must listen on `0.0.0.0` or the machine's
address, not only on `127.0.0.1`, on Linux. Docker Desktop on a Mac reaches the host as
`host.docker.internal`, which is what `prometheus.yml` uses.

## What the dashboard shows

| Panel | Query idea | Reads as |
|---|---|---|
| Requests per second | `rate(llmgate_requests_total)` by `status` | traffic and its mix of 200, 401, 429, 5xx |
| Error rate (5xx) | 5xx requests / all requests | share of requests the gateway failed. 4xx are the client's doing and not counted |
| Cache hit rate | hits / (hits + misses) | how much work the cache saves |
| Breaker state | `llmgate_breaker_state` | 0 closed, 1 **open**, 2 half-open, per provider |
| Latency p50 / p95 / p99 | `histogram_quantile` over `llmgate_request_duration_seconds_bucket` | how long answers take; p99 is the slow tail |
| Tokens per minute, by team | `rate(llmgate_tokens_total)` x 60 | usage per team. The gateway counts tokens, not money |
| Tokens in the time range | `increase(llmgate_tokens_total)` | total per team over the range chosen at the top right |
| Failovers and provider errors | `llmgate_failovers_total`, `llmgate_provider_errors_total` | how often a provider failed and the next one took over |
| Refused requests | `llmgate_rate_limited_total`, `llmgate_budget_rejected_total` | 429s by cause |
| Streams by outcome | `llmgate_streams_total` | complete, cancelled, error |
| Time to first token p95 | `llmgate_stream_first_token_seconds_bucket` | how long a streaming user waits for the first words |
| Budget log write errors | `llmgate_budget_wal_errors` | above 0: budgets might not survive a crash. Shows "log off" when no WAL is configured |

A panel that says **no traffic** has nothing to measure yet; send some requests.

## Notes

- Rates need traffic: with an idle gateway most panels are flat at 0.
- Grafana and Prometheus ports are bound to `127.0.0.1`, so only your own machine can open them.
- The dashboard is a file (`monitoring/grafana/dashboards/llmgate.json`), loaded by provisioning, so it is
  reviewed and versioned like code. Panels cannot be edited in the UI (`allowUiUpdates: false`); change the file instead.
