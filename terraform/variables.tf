variable "cluster_name" {
  description = "Name of the kind cluster. Different from the hand-made one (llmgate) so both can exist."
  type        = string
  default     = "llmgate-tf"
}

variable "repo_url" {
  description = "Git repository Argo CD deploys from (must be public)."
  type        = string
  default     = "https://github.com/devishigera/llmgate.git"
}

variable "git_revision" {
  description = "Branch or tag Argo CD follows."
  type        = string
  default     = "main"
}

variable "image_repository" {
  description = "Signed image published by CI (docs/signing.md)."
  type        = string
  default     = "ghcr.io/devishigera/llmgate"
}

variable "image_tag" {
  description = "Image tag = the commit that CI built and signed. Replace with a newer commit sha to deploy a newer image."
  type        = string
  default     = "8879d649c768e522464160f4331c7b1e782ca95f"
}
