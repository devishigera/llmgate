# 1. The cluster. The kubeconfig goes into this folder (git-ignored) so your normal ~/.kube/config and its
#    current context are not touched. Use it with:  export KUBECONFIG=$PWD/terraform/kubeconfig
resource "kind_cluster" "this" {
  name            = var.cluster_name
  kubeconfig_path = "${path.module}/kubeconfig"
  wait_for_ready  = true
}

# The Helm provider talks to the cluster created above.
provider "helm" {
  kubernetes {
    host                   = kind_cluster.this.endpoint
    cluster_ca_certificate = kind_cluster.this.cluster_ca_certificate
    client_certificate     = kind_cluster.this.client_certificate
    client_key             = kind_cluster.this.client_key
  }
}

# 2. Argo CD. Dex (login with other accounts), notifications and ApplicationSets are switched off: not needed here,
#    and fewer pods start faster on a laptop.
resource "helm_release" "argocd" {
  name             = "argocd"
  namespace        = "argocd"
  create_namespace = true
  repository       = "https://argoproj.github.io/argo-helm"
  chart            = "argo-cd"
  version          = "7.7.5"

  set {
    name  = "dex.enabled"
    value = "false"
  }
  set {
    name  = "notifications.enabled"
    value = "false"
  }
  set {
    name  = "applicationSet.enabled"
    value = "false"
  }

  depends_on = [kind_cluster.this]
}

# 3. Argo Rollouts (canary releases). Installs its own CRDs.
resource "helm_release" "rollouts" {
  name             = "argo-rollouts"
  namespace        = "argo-rollouts"
  create_namespace = true
  repository       = "https://argoproj.github.io/argo-helm"
  chart            = "argo-rollouts"
  version          = "2.37.2"

  depends_on = [kind_cluster.this]
}

# 4. The two Applications, created through the argocd-apps chart (it only writes Application objects).
#    After this, Argo CD deploys everything else from git; Terraform does not touch the gateway again.
resource "helm_release" "apps" {
  name       = "argocd-apps"
  namespace  = "argocd"
  repository = "https://argoproj.github.io/argo-helm"
  chart      = "argocd-apps"
  version    = "2.0.2"

  values = [yamlencode({
    applications = {
      # The gateway: the Helm chart in this repo, with the signed image from ghcr.io.
      llmgate = {
        namespace = "argocd"
        project   = "default"
        source = {
          repoURL        = var.repo_url
          targetRevision = var.git_revision
          path           = "deploy/helm/llmgate"
          helm = {
            parameters = [
              { name = "image.repository", value = var.image_repository },
              { name = "image.tag", value = var.image_tag },
              { name = "image.pullPolicy", value = "IfNotPresent" },
            ]
          }
        }
        destination = {
          server    = "https://kubernetes.default.svc"
          namespace = "llmgate"
        }
        syncPolicy = {
          automated   = { prune = true, selfHeal = true }
          syncOptions = ["CreateNamespace=true"]
        }
      }
      # The small in-cluster Prometheus and the load generator that the canary analysis needs.
      llmgate-monitoring = {
        namespace = "argocd"
        project   = "default"
        source = {
          repoURL        = var.repo_url
          targetRevision = var.git_revision
          path           = "k8s-monitoring"
        }
        destination = {
          server    = "https://kubernetes.default.svc"
          namespace = "monitoring"
        }
        syncPolicy = {
          automated = { prune = true, selfHeal = true }
        }
      }
    }
  })]

  depends_on = [helm_release.argocd, helm_release.rollouts]
}
