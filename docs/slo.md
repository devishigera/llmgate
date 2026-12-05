# Service level objectives (SLOs) and alerts

An **SLO** is a promise about how well the gateway works, written as a number you can measure.
An **SLI** is the thing measured. The **error budget** is how much failure the promise allows.

## The two SLOs

| | SLI (what is measured) | Target | Error budget |
|---|---|---|---|
| **Availability** | share of `/v1/chat` requests that do **not** end in a 5xx | **99.5%** over 30 days | 0.5% of requests may fail |
| **Latency** | share of `/v1/chat` requests that finish within **5 seconds** | **95%** over 30 days | 5% of requests may be slower |

Why these choices:

- Only **5xx** counts as a failure. 401 (bad key), 400 (bad request) and 429 (rate limit or budget) are the caller's doing; the gateway did what it should.
- A 5xx means the gateway or all providers failed (502, 504, 500). A request that failed over to a backup and succeeded is **not** a failure: that is what failover is for.
- 99.5% allows about 3.6 hours of total failure per 30 days. It is a realistic target for one gateway in front of local or cloud models; 99.9% would need redundancy we do not have yet.
- 5 seconds is a generous bound for a chat answer from a small model. It uses the `le="5"` bucket of `llmgate_request_duration_seconds`, which exists in the histogram. Revisit it once real traffic shows what is normal.
- Cache hits are included. They are fast, so they help the latency SLO; that is honest, because users do get those answers fast.

The queries (also on the dashboard) are:

```
availability error ratio = sum(rate(llmgate_requests_total{status=~"5.."}[w])) / sum(rate(llmgate_requests_total[w]))
slow ratio               = 1 - sum(rate(llmgate_request_duration_seconds_bucket{le="5"}[w])) / sum(rate(llmgate_request_duration_seconds_count[w]))
```

## Alerts

Alert rules are in `monitoring/rules/llmgate.rules.yml`. They come in two kinds.

### 1. Alerts on the SLOs: "how fast is the budget burning?"

Paging someone for every single error is noise. Instead we alert when the error budget is being used up **too fast**.
The **burn rate** is how many times faster than allowed it is burning: 1x would use exactly the whole budget in 30 days.

| Alert | Fires when | Severity | Meaning |
|---|---|---|---|
| `LLMGateErrorBudgetFastBurn` | more than **7.2%** of requests failed over the last hour **and** the last 5 minutes (14.4x burn), for 2 min | critical | The budget is gone in about 2 days. Act now |
| `LLMGateErrorBudgetSlowBurn` | more than **3%** failed over the last 6 hours **and** the last 30 minutes (6x burn), for 15 min | warning | A slow leak. Look today |
| `LLMGateLatencySLOBurn` | more than **25%** of requests took over 5 s in the last hour **and** the last 5 minutes (5x burn), for 5 min | warning | Providers are slow or overloaded |

Every one needs **two windows** to agree. The long window proves the problem is real and not a blip; the short window proves it is still happening, so the alert clears soon after the problem is fixed.

### 2. Alerts on causes: "something is wrong underneath"

| Alert | Fires when | Severity |
|---|---|---|
| `LLMGateDown` | Prometheus cannot scrape the gateway for 1 min | critical |
| `LLMGateAllProvidersDown` | every provider's circuit breaker is open for 1 min | critical |
| `LLMGateProviderBreakerOpen` | one provider's breaker is open for 2 min | warning |
| `LLMGateBudgetLogWriteErrors` | the budget log (WAL) has failed writes | warning |

Severity: **critical** = wake someone up; **warning** = look at it during working hours.

## Recording rules

Long queries such as a 6-hour rate are slow to compute on every look. Prometheus computes them once and stores the result under a short name, for example `llmgate:availability_errors:ratio_rate1h`. The alerts read those stored values.

## Testing the alerts

The rules have unit tests in `monitoring/rules/llmgate.rules.test.yml`. Each test feeds made-up numbers (for example "40% of requests fail for 90 minutes") and states which alert must fire, and which must stay quiet.

```
promtool test rules monitoring/rules/llmgate.rules.test.yml
promtool check rules monitoring/rules/llmgate.rules.yml
```

Without `promtool` installed, run it from the Prometheus image:

```
docker run --rm --entrypoint promtool -v "$PWD/monitoring/rules:/rules:ro" prom/prometheus:v2.53.0 test rules /rules/llmgate.rules.test.yml
```

## Seeing the alerts

Open http://localhost:9090/alerts. Each rule is green (inactive), yellow (pending, waiting out its `for:` time) or red (firing).
Nothing sends the alerts anywhere yet (no email or chat): that needs Alertmanager, which is outside this phase. The chaos script (task 5.3) makes the alerts fire for real.
