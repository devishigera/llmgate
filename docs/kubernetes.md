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

## Clean up

```
kind delete cluster --name llmgate
```

## About the key in `k8s/secret.yaml`

It is the public demo key (`lg_live_docker_demo`), as in the Docker image. For anything real, create the Secret from a file that is not in git:
`kubectl create secret generic llmgate-config --from-file=llmgate.json=/path/to/real-config.json`.
A Kubernetes Secret is only base64-encoded, not encrypted; clusters add encryption at rest or an external secret store.
