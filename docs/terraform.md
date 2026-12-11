# Terraform: the whole environment from one command

`terraform/` builds a complete, working LLMGate environment on a laptop, and removes it again. It is local on purpose
(no cloud account, no cost): the cluster is a kind cluster, which is Kubernetes running in Docker containers.

## What `terraform apply` creates

| Step | Resource | Result |
|---|---|---|
| 1 | `kind_cluster.this` | A new kind cluster `llmgate-tf` (the kubeconfig goes to `terraform/kubeconfig`) |
| 2 | `helm_release.argocd` | Argo CD (Dex, notifications and ApplicationSets switched off to keep it small) |
| 3 | `helm_release.rollouts` | Argo Rollouts (canary releases) |
| 4 | `helm_release.apps` | Two Argo CD Applications: the gateway (`deploy/helm/llmgate`) and the in-cluster Prometheus + load generator (`k8s-monitoring/`) |

After step 4 Terraform is done: **Argo CD** deploys the gateway from git, using the **signed multi-architecture image**
from ghcr.io (`docs/signing.md`), and **Argo Rollouts** releases it as a canary (`docs/rollouts.md`). Terraform builds the
platform; git (through Argo CD) owns what runs on it.

## Use it

Needs Docker running, `terraform` (`brew tap hashicorp/tap && brew install hashicorp/tap/terraform`), and the repo public.

```
cd terraform
terraform init
terraform plan
terraform apply
export KUBECONFIG=$PWD/kubeconfig
kubectl get applications -n argocd
kubectl get pods -n llmgate
```

Takes about 3 minutes plus the image download. Remove everything: `terraform destroy`.

Every new terminal needs `export KUBECONFIG=$PWD/kubeconfig` again (the name is `KUBECONFIG`; a misspelt variable is
silently ignored and kubectl talks to some other cluster).

### Deploy a newer image

CI publishes `ghcr.io/devishigera/llmgate:<commit sha>` for every push to `main`. To run another one:

```
terraform apply -var image_tag=<full commit sha>
```

Only the Application's image parameter changes; Argo CD then does a canary release. The default in `variables.tf` is the
last image that was tested.

## Files

| File | Purpose |
|---|---|
| `versions.tf` | Required Terraform version and providers (`tehcyx/kind` ~> 0.6, `hashicorp/helm` ~> 2.17) |
| `variables.tf` | Cluster name, repo URL, git revision, image repository and tag |
| `main.tf` | The four resources above |
| `outputs.tf` | Path of the kubeconfig and the next command to run |
| `.terraform.lock.hcl` | Exact provider builds (committed on purpose, so everyone gets the same ones) |

## State and secrets

Terraform's state (`terraform.tfstate`) records everything it created, including the cluster's client key and
certificates. So `terraform/.gitignore` excludes the state, `.terraform/` and `kubeconfig`: **never commit them.**
The state is a local file here; a team would keep it in a remote, locked backend.

## Checked

- `terraform validate` and `plan`: 4 to add. `apply`: 4 added (cluster in 31 s, Argo CD and Rollouts about 2 min 20 s).
- Argo CD deployed both Applications; the gateway pods ran the signed image.
- **The first attempt failed, and the failure was useful:** the image was amd64 only, so the pods stayed in `ImagePullBackOff`
  with `no match for platform in manifest` on an arm64 Mac. CI now builds amd64 and arm64 on native runners and signs
  the combined image. After `terraform apply -var image_tag=...` (1 to change), Rollouts ran the canary 25% → 50% → 100%
  with the error-rate analysis `Successful`, and the Applications were `Synced` and `Healthy`.

## Limits (on purpose)

- Local kind cluster, not a cloud. A real cloud would replace the `kind_cluster` resource with that provider's cluster
  (and add its network, node pool and IAM); the Helm releases, the Applications and the image flow stay the same.
- The demo config and its keys are public demo values (`values.yaml` in the chart). A real environment keeps the config
  in a Secret that is not in git (`existingSecret`).
- Argo CD is installed with its defaults: no SSO, the initial admin password stays in a Secret in the cluster.
- Nothing stops the cluster from running an unsigned image; that needs an admission policy (`docs/signing.md`).
