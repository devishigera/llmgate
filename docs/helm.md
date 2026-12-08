# Helm chart

`deploy/helm/llmgate` packages the Kubernetes files from `k8s/` as a Helm chart. The plain files in `k8s/` stay as the
simple, readable version; the chart is what Phase 7 (Argo CD, Argo Rollouts) deploys.

## What is in it

| File | Purpose |
|---|---|
| `Chart.yaml` | Name, chart version (`version`) and the gateway version it deploys (`appVersion`) |
| `values.yaml` | Every setting you can change: replicas, image, env, resources, the gateway config |
| `templates/deployment.yaml` | Same Deployment as `k8s/deployment.yaml`, with values filled in |
| `templates/service.yaml`, `configmap.yaml`, `secret.yaml` | Same objects as in `k8s/` |
| `templates/_helpers.tpl` | Shared names and labels |

Two details worth knowing:

- **Checksum annotations.** The pod template carries a hash of the ConfigMap and Secret. Change the config, the hash
  changes, the pod template changes, and Kubernetes replaces the pods. Without it `helm upgrade` would update the Secret
  and leave old pods running with the old config.
- **`existingSecret`.** The Secret in `values.yaml` holds demo keys only. For real use create your own Secret that has
  the key `llmgate.json` and set `--set existingSecret=my-secret`; the chart then creates no Secret of its own.

## Use it (kind cluster, image already loaded)

```
helm lint deploy/helm/llmgate
helm template llmgate deploy/helm/llmgate        # print the YAML, install nothing
helm install llmgate deploy/helm/llmgate
helm upgrade llmgate deploy/helm/llmgate --set replicaCount=3
helm history llmgate
helm rollback llmgate 1
helm uninstall llmgate
```

Do not mix: if the objects were created with `kubectl apply -f k8s/`, run `kubectl delete -f k8s/` before
`helm install`, because Helm refuses to adopt objects it did not create.

## Checked on

kind cluster `llmgate`: install (2 pods Ready), `/health` and `/v1/chat` through a port-forward, upgrade to 3 pods,
rollback to revision 1 (back to 2 pods).
