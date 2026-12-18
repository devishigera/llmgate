#!/usr/bin/env bash
# Final benchmark matrix: engine x connection count x scenario, measured with wrk.
# Writes one CSV (and a small machine-info file) into bench-results/.
#
# Usage:   tools/bench_report.sh
# Options (environment variables):
#   BIN=build-linux-release/llmgate   binary to test (Release build!)
#   CONFIG=config/bench.example.json  base config (its "server" block is replaced)
#   PORT=8080  DURATION=10s  THREADS=2  WORKERS=8
#   CONNS="10 50 200 1000"            connection counts
#   REPS=3                            runs per cell (the CSV keeps all of them)
set -u

BIN="${BIN:-build-linux-release/llmgate}"
CONFIG="${CONFIG:-config/bench.example.json}"
PORT="${PORT:-8080}"
DURATION="${DURATION:-10s}"
THREADS="${THREADS:-2}"
WORKERS="${WORKERS:-8}"
CONNS="${CONNS:-10 50 200 1000}"
REPS="${REPS:-3}"

command -v wrk >/dev/null 2>&1 || { echo "error: wrk missing (sudo apt install -y wrk)" >&2; exit 1; }
[ -x "$BIN" ] || { echo "error: $BIN not found (build with -DCMAKE_BUILD_TYPE=Release)" >&2; exit 1; }

mkdir -p bench-results
STAMP="$(date +%Y%m%d-%H%M%S)"
CSV="bench-results/report-$STAMP.csv"
INFO="bench-results/report-$STAMP-machine.txt"
TMP="bench-results/tmp-report-wrk.txt"
ulimit -n 20000 2>/dev/null || echo "warning: could not raise open-file limit" >&2

{
  echo "date:     $(date -u +%Y-%m-%dT%H:%MZ)"
  echo "commit:   $(git rev-parse --short HEAD 2>/dev/null || echo unknown)"
  echo "cpus:     $(nproc)"
  echo "cpu:      $(grep -m1 -E 'model name|Model name' /proc/cpuinfo 2>/dev/null | sed 's/.*: *//' || true)"
  echo "memory:   $(awk '/MemTotal/ {printf "%.1f GB", $2/1048576}' /proc/meminfo)"
  echo "kernel:   $(uname -sr)"
  echo "os:       $(. /etc/os-release 2>/dev/null; echo "${PRETTY_NAME:-unknown}")"
  echo "wrk:      $(wrk --version 2>&1 | head -1)"
  echo "binary:   $BIN"
  echo "settings: duration=$DURATION wrk_threads=$THREADS epoll_workers=$WORKERS reps=$REPS conns=[$CONNS]"
} > "$INFO"

# wrk prints latencies like 850.00us, 1.23ms, 1.2s; convert to microseconds.
to_us() {
  awk -v v="$1" 'BEGIN {
    if (v ~ /us$/) { sub(/us$/,"",v); printf "%.0f", v }
    else if (v ~ /ms$/) { sub(/ms$/,"",v); printf "%.0f", v*1000 }
    else if (v ~ /s$/)  { sub(/s$/,"",v);  printf "%.0f", v*1000000 }
    else printf ""
  }'
}

SERVER_PID=""
stop_server() { [ -n "$SERVER_PID" ] && { kill "$SERVER_PID" 2>/dev/null; wait "$SERVER_PID" 2>/dev/null; SERVER_PID=""; }; }
trap 'stop_server' EXIT

start_server() {  # $1 = backend
  PORT=$((PORT + 1))
  sed '0,/{/s//{ "server": {"backend":"'"$1"'","worker_threads":'"$WORKERS"',"max_connections":20000},/' "$CONFIG" > "bench-results/cfg-$1.json"
  LLMGATE_LOG_LEVEL=off LLMGATE_PORT="$PORT" "$BIN" --config "bench-results/cfg-$1.json" > /dev/null 2>&1 &
  SERVER_PID=$!
  for _ in $(seq 1 50); do
    curl -s -o /dev/null "http://127.0.0.1:${PORT}/health" && return 0
    sleep 0.2
  done
  echo "error: $1 server did not start" >&2; return 1
}

echo "engine,scenario,connections,rep,requests_per_sec,p50_us,p99_us,non2xx,socket_errors" > "$CSV"

for backend in httplib epoll; do
  for scenario in cache-hit cache-miss; do
    script="tools/post.lua"; [ "$scenario" = "cache-miss" ] && script="tools/post_unique.lua"
    for c in $CONNS; do
      for rep in $(seq 1 "$REPS"); do
        start_server "$backend" || exit 1
        curl -s -o /dev/null -H 'Authorization: Bearer lg_live_testkey' -H 'Content-Type: application/json' \
          -d '{"model":"mock","messages":[{"role":"user","content":"hello"}]}' "http://127.0.0.1:${PORT}/v1/chat"
        wrk -t"$THREADS" -c"$c" -d"$DURATION" --latency -s "$script" "http://127.0.0.1:${PORT}/v1/chat" > "$TMP" 2>&1
        rps=$(awk '/Requests\/sec/ {print $2}' "$TMP")
        p50=$(to_us "$(awk '$1=="50%" {print $2}' "$TMP")")
        p99=$(to_us "$(awk '$1=="99%" {print $2}' "$TMP")")
        non2xx=$(awk '/Non-2xx/ {print $NF}' "$TMP"); non2xx="${non2xx:-0}"
        serr=$(grep -c 'Socket errors' "$TMP")
        echo "$backend,$scenario,$c,$rep,${rps:-},${p50:-},${p99:-},$non2xx,$serr" | tee -a "$CSV"
        stop_server
        sleep 1
      done
    done
  done
done
rm -f "$TMP"
echo
echo "Done. CSV: $CSV   machine info: $INFO"
