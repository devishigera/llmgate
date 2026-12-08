# Canary releases with Argo Rollouts

A normal rolling update only asks "did the new pods start?". A broken config can start fine and still fail every
request. The Rollout in the Helm chart (`deploy/helm/llmgate/templates/rollout.yaml`) therefore releases in steps and
measures the new pods while it does.

## How a release goes

| Step | What happens |
|---|---|
| 1 | 25% of the pods (1 of 4) run the new version |
| 2 | pause 60 s; **from here an analysis runs in the background** |
| 3 | 50% of the pods |
| 4 | pause 60 s, then 100% |

The analysis (`templates/analysistemplate.yaml`) asks Prometheus every 15 s (6 times, after a 20 s delay):

```
5xx answers per second / all answers per second      for the NEW pods only
```

More than 5% (`rollout.analysis.maxErrorRatio`) counts as a failure; a second failure aborts the rollout and the new
pods are removed. The old pods never stopped serving. "New pods only" works because Prometheus puts the Rollouts label
`rollouts-pod-template-hash` on every metric (see `k8s-monitoring/prometheus.yaml`), and the Rollout passes the hash of
the new pods to the query.

## Pieces

- `k8s-monitoring/prometheus.yaml`: a small Prometheus inside the cluster (the Docker Compose one in `monitoring/`
  cannot see the pods). Namespace `monitoring`.
- `k8s-monitoring/loadgen.yaml`: about 5 requests per second to the Service, so the new pods receive traffic while they
  are judged. Without traffic the query returns nothing, and the check passes by default (see Limits).
- Argo Rollouts controller: `kubectl apply -n argo-rollouts --server-side -f` the release `install.yaml` (v1.7.2).
- Viewer: `brew install argoproj/tap/kubectl-argo-rollouts`, then `kubectl argo rollouts get rollout llmgate -n llmgate --watch`.

## Tested on kind

1. **Good release** (a harmless env change): 25%, pause, 50%, pause, 100%. AnalysisRun `Successful`.
2. **Bad release** (the only provider pointed at `http://127.0.0.1:1`, so every request that reaches a new pod
   fails with a 5xx; the pod still passes `/health`): AnalysisRun `Failed`, rollout `Degraded`, the 4 old pods stayed
   stable. Argo CD showed `Degraded` because git asked for something that was rejected.
3. **Fix in git**: `git revert` of the bad commit; the rollout returned to `Healthy`.

## Limits (on purpose)

- **No traffic, no judgement.** If no requests reach the new pods the query returns nothing and the check passes
  (`len(result) == 0`). The load generator exists for the demo; a real setup would also require a minimum request rate.
- **Weights come from pod counts**, not from a traffic router: with 4 pods, 25% is 1 pod and the Service spreads
  requests across the pods about evenly. A service mesh or ingress could split by exact percentage.
- **Only the 5xx ratio is judged.** Latency (the SLO in `docs/slo.md`) could be a second metric in the same template.
- The in-cluster Prometheus keeps 2 hours of data and has no persistence; it is a tool for the analysis, not a dashboard.
