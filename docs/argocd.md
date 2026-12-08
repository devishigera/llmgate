# GitOps with Argo CD

Argo CD runs inside the cluster and keeps it equal to what git says. `argocd/application.yaml` is the one object you
apply by hand. It says: "deploy the Helm chart at `deploy/helm/llmgate`, branch `main`, into namespace `llmgate`."
From then on you do not run `kubectl apply` or `helm upgrade` for the gateway: you change git, and Argo CD follows.

## Set up (kind cluster, once)

```
kubectl create namespace argocd
curl -L -o /tmp/argocd-install.yaml https://raw.githubusercontent.com/argoproj/argo-cd/v2.13.2/manifests/install.yaml
kubectl apply -n argocd --server-side -f /tmp/argocd-install.yaml
kubectl wait --for=condition=Ready pods --all -n argocd --timeout=300s
kubectl apply -f argocd/application.yaml
kubectl get applications -n argocd
```

`--server-side` is needed because some Argo CD objects are too large for a normal apply. The version is pinned
(`v2.13.2`) so the setup does not change under you. If the gateway was installed with `helm install` before, run
`helm uninstall llmgate` first: two owners for the same objects would fight.

## The two settings that make it GitOps

- `automated`: Argo CD applies changes from git on its own, without anyone pressing Sync.
- `selfHeal: true`: if someone changes the cluster by hand, Argo CD puts it back. `prune: true` deletes objects that
  were removed from git.

## Checked

Application `Synced` and `Healthy`, 2 pods in namespace `llmgate`. After `kubectl scale deployment/llmgate -n llmgate
--replicas=5`, the extra pods were removed within seconds and the Application stayed `Synced`. `/v1/chat` answered
through a port-forward.

## Limits (on purpose)

- Local kind cluster only; the repo must be public so Argo CD can read it without credentials.
- The chart deploys the demo Secret from `values.yaml` (public demo keys). A real setup would use `existingSecret`
  with a Secret kept outside git, or an external secret store.
- The image `llmgate:dev` is loaded into kind by hand. A registry plus signed images comes with the cosign step.
