#!/usr/bin/env bash
# Does a rolling restart (and the deletion of a pod) drop any request?
#
#   tools/k8s_rollout_test.sh
#
# Needs the kind cluster from docs/kubernetes.md. It runs a small load generator INSIDE the cluster
# (a pod made from the gateway image, which has bash), sends about 10 requests a second to the Service
# while the Deployment is restarted and one pod is deleted, then counts the answers.
# Every line is the status line of one request; anything other than "HTTP/1.1 200 OK" is a failure.
#
# Variables: KEY (demo key), IMAGE (llmgate:dev), SOAK (seconds of traffic before and after, default 5)
set -u

KEY="${KEY:-lg_live_docker_demo}"
IMAGE="${IMAGE:-llmgate:dev}"
SOAK="${SOAK:-5}"
TARGET_HOST="${TARGET_HOST:-llmgate}"
TARGET_PORT="${TARGET_PORT:-80}"

# The loop that runs inside the load generator. One request per round: open a connection with bash's
# built-in /dev/tcp, send a chat request, keep the first line of the answer.
LOOP=$(cat <<LOOP_EOF
body='{"model":"m","messages":[{"role":"user","content":"hi"}]}'
while true; do
  (
    exec 3<>/dev/tcp/$TARGET_HOST/$TARGET_PORT || exit 1
    printf 'POST /v1/chat HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer $KEY\r\nContent-Type: application/json\r\nContent-Length: %d\r\nConnection: close\r\n\r\n%s' "\${#body}" "\$body" >&3
    read -r -t 5 line <&3
    echo "\${line:-no-response}" | tr -d '\r'
  ) 2>/dev/null || echo "connect-failed"
  sleep 0.1
done
LOOP_EOF
)
if [ "${PRINT_LOOP:-0}" = "1" ]; then printf '%s\n' "$LOOP"; exit 0; fi

if [ "$(kubectl config current-context 2>/dev/null)" != "kind-llmgate" ]; then
  echo "refusing to run: the kubectl context is not kind-llmgate (it is '$(kubectl config current-context 2>/dev/null)')" >&2
  exit 2
fi

cleanup() { kubectl delete pod loadgen --ignore-not-found --wait=false >/dev/null 2>&1; }
trap cleanup EXIT
cleanup
sleep 1

echo "== starting the load generator inside the cluster"
kubectl run loadgen --image="$IMAGE" --image-pull-policy=Never --restart=Never --command -- bash -c "$LOOP" >/dev/null || exit 1
kubectl wait --for=condition=Ready pod/loadgen --timeout=60s >/dev/null || { echo "load generator did not start" >&2; exit 1; }
echo "   sending traffic for $SOAK s before anything happens"
sleep "$SOAK"

echo "== rolling restart of the Deployment"
kubectl rollout restart deployment/llmgate >/dev/null
kubectl rollout status deployment/llmgate --timeout=120s | sed 's/^/   /'

echo "== deleting one pod while traffic flows"
VICTIM=$(kubectl get pods -l app.kubernetes.io/name=llmgate -o jsonpath='{.items[0].metadata.name}')
kubectl delete pod "$VICTIM" --wait=false | sed 's/^/   /'
kubectl rollout status deployment/llmgate --timeout=120s | sed 's/^/   /'
echo "   sending traffic for $SOAK s after"
sleep "$SOAK"

echo "== result: status line of every request, counted"
# Read the log once. The load generator keeps sending, so reading it twice would count different requests.
LOGS=$(kubectl logs loadgen)
printf '%s\n' "$LOGS" | sort | uniq -c | sed 's/^/   /'
TOTAL=$(printf '%s\n' "$LOGS" | grep -c .)
OK=$(printf '%s\n' "$LOGS" | grep -c '^HTTP/1.1 200')
echo "   $OK of $TOTAL requests succeeded"
[ "$OK" = "$TOTAL" ] && echo "   PASS: no request was dropped" || echo "   FAIL: $((TOTAL - OK)) requests were dropped"
[ "$OK" = "$TOTAL" ]
