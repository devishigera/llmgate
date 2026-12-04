#!/usr/bin/env bash
# Starts the image, checks that it works, stops it, and checks that it stopped cleanly.
#
# Usage:  tools/docker_smoke.sh [image]        (default image: llmgate:dev)
# Uses the demo config and demo key that are built into the image.
set -u

IMAGE="${1:-llmgate:dev}"
NAME="llmgate-smoke-$$"
PORT="${PORT:-18080}"
KEY="lg_live_docker_demo"
FAILED=0

pass() { echo "  ok    $1"; }
fail() { echo "  FAIL  $1"; FAILED=1; }

cleanup() { docker rm -f "$NAME" >/dev/null 2>&1; }
trap cleanup EXIT

echo "image: $IMAGE"
docker run -d --name "$NAME" -p "127.0.0.1:${PORT}:8080" "$IMAGE" >/dev/null || { echo "could not start the container"; exit 1; }

# 1. becomes healthy (the image's own health check)
status="starting"
for _ in $(seq 1 40); do
  status="$(docker inspect --format '{{.State.Health.Status}}' "$NAME" 2>/dev/null || echo unknown)"
  [ "$status" = "healthy" ] && break
  [ "$(docker inspect --format '{{.State.Running}}' "$NAME" 2>/dev/null)" = "true" ] || break
  sleep 1
done
if [ "$status" = "healthy" ]; then pass "container became healthy"; else fail "health status is '$status'"; fi

# 2. answers requests from outside the container
code="$(curl -s -o /dev/null -w '%{http_code}' "http://127.0.0.1:${PORT}/health")"
[ "$code" = "200" ] && pass "GET /health -> 200" || fail "GET /health -> $code"

reply="$(curl -s -H "Authorization: Bearer ${KEY}" -d '{"model":"m","messages":[{"role":"user","content":"hello"}]}' "http://127.0.0.1:${PORT}/v1/chat")"
case "$reply" in *'"content"'*) pass "POST /v1/chat answers" ;; *) fail "POST /v1/chat gave: $reply" ;; esac

code="$(curl -s -o /dev/null -w '%{http_code}' -d '{}' "http://127.0.0.1:${PORT}/v1/chat")"
[ "$code" = "401" ] && pass "no key -> 401" || fail "no key -> $code"

stream="$(curl -s -N -H "Authorization: Bearer ${KEY}" -d '{"model":"m","stream":true,"messages":[{"role":"user","content":"stream please"}]}' "http://127.0.0.1:${PORT}/v1/chat")"
case "$stream" in *'event: delta'*'event: done'*) pass "streaming answers (SSE)" ;; *) fail "streaming gave: $stream" ;; esac

# 3. runs as a normal user, not root
uid="$(docker exec "$NAME" id -u 2>/dev/null)"
[ "$uid" = "10001" ] && pass "runs as uid 10001" || fail "runs as uid '$uid'"

# 4. stops cleanly on SIGTERM (what docker stop and Kubernetes send)
docker stop "$NAME" >/dev/null
exit_code="$(docker inspect --format '{{.State.ExitCode}}' "$NAME" 2>/dev/null)"
[ "$exit_code" = "0" ] && pass "docker stop -> exit code 0" || fail "docker stop -> exit code $exit_code"
docker logs "$NAME" 2>&1 | grep -q '"msg":"shutdown_complete"' && pass "logged shutdown_complete" || fail "no shutdown_complete in the logs"

if [ "$FAILED" -eq 0 ]; then echo "SMOKE TEST PASSED"; else echo "SMOKE TEST FAILED"; echo "--- container logs ---"; docker logs "$NAME" 2>&1 | tail -20; fi
exit "$FAILED"
