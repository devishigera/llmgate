terraform {
  required_version = ">= 1.5"

  required_providers {
    # Creates a kind cluster (Kubernetes inside Docker containers).
    kind = {
      source  = "tehcyx/kind"
      version = "~> 0.6"
    }
    # Installs Helm charts. Pinned to 2.x on purpose: version 3 changed the provider block syntax.
    helm = {
      source  = "hashicorp/helm"
      version = "~> 2.17"
    }
  }
}
