# Running LLMGate on Kubernetes (local, with kind)

`kind` runs a small Kubernetes cluster inside Docker on your own computer. The manifests are in `k8s/`.

## The pieces

| File | Kubernetes object | What it is |
|---|---|---|
| `k8s/deployment.yaml` | Deployment | Keeps 2 copies (pods) of the gateway running and replaces them one at a time on an update |
| `k8s/service.yaml` | Service | One stable address (`llmgate`, port 80) in front of all the pods; it spreads requests across them |
| `k8s/configmap.yaml` | ConfigMap | Non-secret settings, passed to the gateway as environment variables |
| `k8s/secret.yaml` | Secret | The gateway's config file, because it holds the hashes of the API keys |

Things in the Deployment worth knowing:

- **Resources.** `requests` is what the scheduler reserves for each pod; `limits` is the most it may use. A pod above its memory limit is killed and restarted.
- **Non-root.** The pod runs as user 10001 (as the image does), cannot gain extra privileges and drops all Linux capabilities.
- **Rolling update.** `maxUnavailable: 0` means an old pod is removed only after its replacement runs, so an update does not drop capacity.
- **`enableServiceLinks: false`.** By default Kubernetes adds environment variables for every Service into every pod, named after the Service. Our Service is called `llmgate`, so each pod would get `LLMGATE_PORT=tcp://10.96.x.x:80`, which collides with the gateway's own `LLMGATE_PORT` setting (the listen port) and stops it at startup with `LLMGATE_PORT must be a number from 1 to 65535`. We hit exactly this. Turning the links off avoids it.
- **`terminationGracePeriodSeconds: 30`.** When a pod is deleted, Kubernetes sends SIGTERM and waits up to 30 s before SIGKILL. The gateway finishes running requests within 8 s (`LLMGATE_SHUTDOWN_SECONDS`), so it exits cleanly.
- **The budget log** is in an `emptyDir`: it lives as long as the pod and is lost when the pod is replaced. A real deployment would use a persistent volume. With several pods each has its own log, which ties in with the rate-limit note below.

## Run it

```
kind create cluster --name llmgate
kubectl config current-context
docker build -t llmgate:dev .
kind load docker-image llmgate:dev --name llmgate
kubectl apply -f k8s/
kubectl rollout status deployment/llmgate
kubectl get pods -o wide
```

`kubectl config current-context` must print `kind-llmgate`. If it prints anything else, stop: the next commands would act on a different cluster.

The cluster cannot pull `llmgate:dev` from the internet, because it exists only on your computer; `kind load` copies it into the cluster.

Try it through the Service (this keeps running; use a second terminal for curl):

```
kubectl port-forward svc/llmgate 8081:80
curl -s localhost:8081/health
curl -s -H 'Authorization: Bearer lg_live_docker_demo' -d '{"model":"m","messages":[{"role":"user","content":"hi"}]}' localhost:8081/v1/chat
```

Look at what the pods print, and at the objects:

```
kubectl logs deployment/llmgate --tail=5
kubectl describe deployment llmgate
```

## Probes and graceful termination

- **Readiness probe** (`/health` every 5 s). A pod that does not answer twice in a row is taken out of the Service, so it gets no traffic. A new pod only starts receiving requests once it passes.
- **Liveness probe** (`/health` every 10 s, after a 10 s delay). Three misses in a row and Kubernetes restarts the container. This rescues a gateway that is stuck but still running.
- **`preStop: sleep 5`.** When a pod is deleted (an update, a scale-down, a node drain), Kubernetes does two things at the same time: it starts removing the pod from the Service, and it sends the stop signal. Spreading the removal to every node takes a second or two. The gateway, on the signal, immediately stops accepting connections (Phase 3), so a request sent in that gap would be refused. The `preStop` hook runs first and delays the signal by 5 s, so the pod is out of the Service before it begins to shut down.
- **Time budget.** 5 s (`preStop`) + up to 8 s (the gateway drains running requests) = 13 s, inside `terminationGracePeriodSeconds: 30`.
- `/health` only says "the process answers". It does not check providers on purpose: if the provider is down the gateway should still run and fail over, not be restarted in a loop.

### Proving it: the rollout test

`tools/k8s_rollout_test.sh` starts a load generator inside the cluster (about 10 requests a second to the Service), then restarts the Deployment, deletes one pod, and counts the status line of every request. It prints `PASS` only if all of them were `HTTP/1.1 200 OK`.

```
tools/k8s_rollout_test.sh
```

To see what the probes and the hook change, run it once with the Deployment from 6.1 (no probes, no `preStop`) and once after `kubectl apply -f k8s/`. A dropped request shows as `connect-failed` or `no-response`. The first run may or may not drop requests (a quiet single-node cluster is lucky); the second must not.

## Clean up

```
kind delete cluster --name llmgate
```

## About the key in `k8s/secret.yaml`

It is the public demo key (`lg_live_docker_demo`), as in the Docker image. For anything real, create the Secret from a file that is not in git:
`kubectl create secret generic llmgate-config --from-file=llmgate.json=/path/to/real-config.json`.
A Kubernetes Secret is only base64-encoded, not encrypted; clusters add encryption at rest or an external secret store.
