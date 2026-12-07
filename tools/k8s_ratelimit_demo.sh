#!/usr/bin/env bash
# Shows that rate limits are per pod: the same key gets MORE requests through when there are more pods.
#
#   tools/k8s_ratelimit_demo.sh
#
# Needs the kind cluster from docs/kubernetes.md and the key "ratedemo" (burst 10, 1 request a second)
# from k8s/secret.yaml. For 1, 2 and 3 pods it fires 100 requests as fast as possible at the Service from a pod
# inside the cluster and counts how many were allowed (200) and how many were refused (429).
# At the end it puts the Deployment back to 2 pods.
set -u

KEY="${KEY:-lg_live_ratelimit_demo}"
IMAGE="${IMAGE:-llmgate:dev}"
REQUESTS="${REQUESTS:-100}"
TARGET_HOST="${TARGET_HOST:-llmgate}"
TARGET_PORT="${TARGET_PORT:-80}"

LOOP=$(cat <<LOOP_EOF
body='{"model":"m","messages":[{"role":"user","content":"hi"}]}'
for i in \$(seq 1 $REQUESTS); do
  (
    exec 3<>/dev/tcp/$TARGET_HOST/$TARGET_PORT || exit 1
    printf 'POST /v1/chat HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer $KEY\r\nContent-Type: application/json\r\nContent-Length: %d\r\nConnection: close\r\n\r\n%s' "\${#body}" "\$body" >&3
    read -r -t 5 line <&3
    echo "\${line:-no-response}" | tr -d '\r'
  ) 2>/dev/null || echo "connect-failed"
done
LOOP_EOF
)
if [ "${PRINT_LOOP:-0}" = "1" ]; then printf '%s\n' "$LOOP"; exit 0; fi

if [ "$(kubectl config current-context 2>/dev/null)" != "kind-llmgate" ]; then
  echo "refusing to run: the kubectl context is not kind-llmgate (it is '$(kubectl config current-context 2>/dev/null)')" >&2
  exit 2
fi

cleanup() { kubectl delete pod ratetest --ignore-not-found --wait=false >/dev/null 2>&1; kubectl scale deployment/llmgate --replicas=2 >/dev/null 2>&1; }
trap cleanup EXIT

printf '\n%-6s %-9s %-9s %s\n' "pods" "allowed" "refused" "(of $REQUESTS requests, one client, one key: burst 10, 1 per second)"
for n in 1 2 3; do
  kubectl scale deployment/llmgate --replicas=$n >/dev/null
  kubectl rollout status deployment/llmgate --timeout=120s >/dev/null || { echo "rollout failed" >&2; exit 1; }
  sleep 12          # let every pod's token bucket refill
  kubectl delete pod ratetest --ignore-not-found --wait=true >/dev/null 2>&1
  kubectl run ratetest --image="$IMAGE" --image-pull-policy=Never --restart=Never --command -- bash -c "$LOOP" >/dev/null || exit 1
  kubectl wait --for=jsonpath='{.status.phase}'=Succeeded pod/ratetest --timeout=120s >/dev/null || { echo "test pod did not finish" >&2; exit 1; }
  LOGS=$(kubectl logs ratetest)
  ALLOWED=$(printf '%s\n' "$LOGS" | grep -c '^HTTP/1.1 200')
  REFUSED=$(printf '%s\n' "$LOGS" | grep -c '^HTTP/1.1 429')
  printf '%-6s %-9s %-9s\n' "$n" "$ALLOWED" "$REFUSED"
done
echo
echo "The limit is a property of each pod, so the more pods, the more a single client may send."
