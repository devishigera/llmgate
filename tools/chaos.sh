#!/usr/bin/env bash
# Chaos test for LLMGate: break things on purpose and watch the gateway cope.
#
#   tools/chaos.sh path/to/llmgate            (waits for Enter at the screenshot points)
#   AUTO=1 tools/chaos.sh path/to/llmgate     (no waiting; for scripts)
#
# Starts a fake Ollama (primary provider) and a gateway with a mock backup, then runs:
#   1. baseline        everything healthy
#   2. kill provider   the primary dies; requests must fail over; the breaker must open, then recover
#   3. slow provider   the primary answers after 6 seconds: latency goes up, nothing fails
#   4. flood           a small-quota team hammers the gateway: 429s, the others stay fine
# Open Grafana (http://localhost:3000) beside it. The script needs only bash, curl, python3.
#
# Variables: GW_PORT (default 9000), FAKE_PORT (11999), AUTO (0)
set -u

GATEWAY="${1:-}"
if [ -z "$GATEWAY" ] || [ ! -x "$GATEWAY" ]; then
  echo "usage: tools/chaos.sh path/to/llmgate   (the built gateway program)" >&2
  exit 2
fi
HERE="$(cd "$(dirname "$0")" && pwd)"
GW_PORT="${GW_PORT:-9000}"
FAKE_PORT="${FAKE_PORT:-11999}"
AUTO="${AUTO:-0}"
KEY_MAIN="lg_live_chaos_main"
KEY_FLOOD="lg_live_chaos_flood"
URL="http://127.0.0.1:$GW_PORT"
WORK="$(mktemp -d)"
FAKE_PID=""
GW_PID=""

hash_of() { printf '%s' "$1" | shasum -a 256 | cut -d' ' -f1; }

cleanup() {
  [ -n "$GW_PID" ] && kill "$GW_PID" 2>/dev/null
  [ -n "$FAKE_PID" ] && kill "$FAKE_PID" 2>/dev/null
  rm -rf "$WORK"
}
trap cleanup EXIT

say()  { printf '\n\033[1m== %s\033[0m\n' "$*"; }
note() { printf '   %s\n' "$*"; }
pause() {
  if [ "$AUTO" = "1" ]; then sleep 3; return; fi
  printf '\n   >>> %s\n   >>> Press Enter to continue ' "$1"
  read -r _
}

start_fake() {
  python3 "$HERE/fake_ollama.py" "$FAKE_PORT" &
  FAKE_PID=$!
  for _ in $(seq 1 30); do
    curl -s -o /dev/null "http://127.0.0.1:$FAKE_PORT/control" && return 0
    sleep 0.2
  done
  echo "fake ollama did not start" >&2; exit 1
}

fake() { curl -s -o /dev/null "http://127.0.0.1:$FAKE_PORT/control?$1"; }

# send_batch KEY COUNT PAUSE_SECONDS LABEL   (sequential, every question different so the cache never answers)
send_batch() {
  local key="$1" count="$2" gap="$3" label="$4" out="$WORK/batch.txt" i
  : > "$out"
  for i in $(seq 1 "$count"); do
    curl -s -w ' HTTP%{http_code}\n' -H "Authorization: Bearer $key" \
      -d "{\"model\":\"m\",\"messages\":[{\"role\":\"user\",\"content\":\"$label $RANDOM $i\"}]}" \
      "$URL/v1/chat" | sed -n 's/.*"provider":"\([^"]*\)".*HTTP\([0-9]*\)/\2 answered by \1/p;/error/s/.*HTTP\([0-9]*\)$/\1 error/p' >> "$out"
    sleep "$gap"
  done
  summarise "$out"
}

summarise() { sort "$1" | uniq -c | sed 's/^/   /'; }

show_metrics() {
  curl -s "$URL/metrics" | grep -E '^llmgate_(breaker_state|failovers_total|provider_errors_total|rate_limited_total|budget_rejected_total)' | sed 's/^/   /'
}

# ---- set up ------------------------------------------------------------------------------
say "Starting a fake Ollama on port $FAKE_PORT and the gateway on port $GW_PORT"
cat > "$WORK/gw.json" <<JSON
{ "listen": "0.0.0.0:$GW_PORT", "max_body_bytes": 1048576,
  "cache": { "capacity": 10000, "ttl_seconds": 600 },
  "providers": [
    { "name": "primary", "type": "ollama", "url": "http://127.0.0.1:$FAKE_PORT", "timeout_ms": 15000, "priority": 1 },
    { "name": "backup",  "type": "mock", "priority": 2 } ],
  "circuit_breaker": { "failure_threshold": 5, "cool_down_seconds": 20 },
  "keys": [
    { "team": "main",  "key_sha256": "$(hash_of $KEY_MAIN)",
      "rate_limit": { "burst": 100, "per_second": 50 }, "daily_token_budget": 10000000 },
    { "team": "flood", "key_sha256": "$(hash_of $KEY_FLOOD)",
      "rate_limit": { "burst": 10, "per_second": 5 }, "daily_token_budget": 300 } ] }
JSON
start_fake
LLMGATE_LOG_LEVEL=warn "$GATEWAY" --config "$WORK/gw.json" > "$WORK/gateway.log" 2>&1 &
GW_PID=$!
for _ in $(seq 1 50); do
  curl -s -o /dev/null "$URL/health" && break
  sleep 0.2
done
curl -s -o /dev/null "$URL/health" || { echo "gateway did not start:"; cat "$WORK/gateway.log"; exit 1; }
note "gateway is up. Prometheus (port 9000 in monitoring/prometheus.yml) will see it if GW_PORT is 9000."

# ---- 1. baseline -------------------------------------------------------------------------
say "1. Baseline: everything healthy (expect: all answered by primary)"
send_batch "$KEY_MAIN" 15 0.2 baseline
pause "Dashboard: steady 200s, both breakers closed. This is your 'before' screenshot."

# ---- 2. kill the provider ----------------------------------------------------------------
say "2. Kill the primary provider (expect: failover to backup, then the breaker opens)"
kill "$FAKE_PID"; wait "$FAKE_PID" 2>/dev/null; FAKE_PID=""
note "primary is dead: the gateway now gets 'connection refused'"
send_batch "$KEY_MAIN" 20 0.4 killed
note "breaker and failover counters right now:"
show_metrics
pause "Dashboard: breaker for 'primary' is OPEN (red); failovers and provider errors went up; requests still 200. This is the main screenshot."

say "   Recovery: bring the primary back (the breaker waits 20 s, tests it, then closes)"
start_fake
note "waiting 22 s for the breaker's cool-down ..."
sleep 22
send_batch "$KEY_MAIN" 10 1 recovered
note "breaker state after recovery (0 = closed):"
show_metrics | grep breaker_state

# ---- 3. slow provider --------------------------------------------------------------------
say "3. Slow provider: the primary takes 6 s per answer (expect: all succeed, but slowly)"
fake "mode=slow&delay_ms=6000"
rm -f "$WORK/slow.txt"
SLOW_PIDS=()
for i in $(seq 1 10); do
  ( curl -s -w ' HTTP%{http_code} %{time_total}s\n' -H "Authorization: Bearer $KEY_MAIN" \
      -d "{\"model\":\"m\",\"messages\":[{\"role\":\"user\",\"content\":\"slow $RANDOM $i\"}]}" "$URL/v1/chat" \
      | sed -n 's/.*"provider":"\([^"]*\)".*HTTP\([0-9]*\) \([0-9.]*\)s/\2 answered by \1 in \3s/p' >> "$WORK/slow.txt" ) &
  SLOW_PIDS+=($!)
done
wait "${SLOW_PIDS[@]}"
sort "$WORK/slow.txt" | sed 's/^/   /'
note "(a few may take twice as long: the server handles a limited number of connections at once, the rest wait their turn)"
fake "mode=ok"
pause "Dashboard: the latency panel (p95/p99) jumped to about 6 s. Nothing failed, so the error rate stays 0%."

# ---- 4. flood ----------------------------------------------------------------------------
say "4. Flood: team 'flood' (small quota) sends 300 requests, 30 at a time"
rm -f "$WORK/flood.txt"
seq 1 300 | xargs -P 30 -I{} sh -c "curl -s -o /dev/null -w '%{http_code}\n' -H 'Authorization: Bearer $KEY_FLOOD' -d '{\"model\":\"m\",\"messages\":[{\"role\":\"user\",\"content\":\"flood {} \$\$\"}]}' $URL/v1/chat" > "$WORK/flood.txt"
sort "$WORK/flood.txt" | uniq -c | sed 's/^/   /'
note "the quota is also small in tokens (300 a day). After a short rest, 10 slower requests use it up:"
sleep 3
send_batch "$KEY_FLOOD" 10 0.3 budget
note "meanwhile the other team still gets answers:"
send_batch "$KEY_MAIN" 5 0.1 after-flood
show_metrics | grep -E 'rate_limited|budget_rejected'
pause "Dashboard: 'Refused requests' shows rate-limited and budget-exceeded 429s; the main team is unaffected."

say "Done. Screenshots to keep: step 2 (breaker open + failover) and step 3 (latency)."
