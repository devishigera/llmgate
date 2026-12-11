output "kubeconfig_path" {
  description = "Use it with: export KUBECONFIG=<this path>"
  value       = abspath(kind_cluster.this.kubeconfig_path)
}

output "next_steps" {
  value = "export KUBECONFIG=${abspath(kind_cluster.this.kubeconfig_path)} && kubectl get applications -n argocd"
}
