#!/usr/bin/env bash
# Compares the two server engines (httplib thread-per-connection vs epoll)
# with wrk at several connection counts. Writes a Markdown table.
#
# Usage:   tools/compare_engines.sh
# Options (environment variables):
#   BIN=build-linux-release/llmgate   binary to test (build it in Release mode)
#   CONFIG=config/bench.example.json  base config (its "server" block is replaced)
#   PORT=8080  DURATION=15s  THREADS=2
#   CONNS="10 50 200 1000"            connection counts to try
#   WORKERS=8                         epoll worker threads
set -u

BIN="${BIN:-build-linux-release/llmgate}"
CONFIG="${CONFIG:-config/bench.example.json}"
BASE_PORT="${PORT:-8080}"   # each run uses the next port, so leftover TIME_WAIT sockets never block a start
PORT="$BASE_PORT"
DURATION="${DURATION:-15s}"
THREADS="${THREADS:-2}"
CONNS="${CONNS:-10 50 200 1000}"
WORKERS="${WORKERS:-8}"

command -v wrk >/dev/null 2>&1 || { echo "error: wrk missing (sudo apt install -y wrk)" >&2; exit 1; }
[ -x "$BIN" ] || { echo "error: $BIN not found (build with -DCMAKE_BUILD_TYPE=Release)" >&2; exit 1; }

mkdir -p bench-results
STAMP="$(date +%Y%m%d-%H%M%S)"
OUT="bench-results/compare-$STAMP.md"
RAW="bench-results/compare-$STAMP-raw.txt"
ulimit -n 20000 2>/dev/null || echo "warning: could not raise open-file limit; 1000 connections may fail" >&2

make_config() {  # $1 = backend, $2 = output file
  # put a "server" block right after the first "{" of the base config
  sed '0,/{/s//{ "server": {"backend":"'"$1"'","worker_threads":'"$WORKERS"',"max_connections":20000},/' "$CONFIG" > "$2"
}

start_server() {  # $1 = backend
  PORT=$((PORT + 1))
  make_config "$1" "bench-results/cfg-$1.json"
  LLMGATE_LOG_LEVEL=off LLMGATE_PORT="$PORT" "$BIN" --config "bench-results/cfg-$1.json" >> "$RAW" 2>&1 &
  SERVER_PID=$!
  for _ in $(seq 1 50); do
    curl -s -o /dev/null "http://127.0.0.1:${PORT}/health" && return 0
    sleep 0.2
  done
  echo "error: $1 server did not start" >&2; return 1
}

stop_server() { kill "$SERVER_PID" 2>/dev/null; wait "$SERVER_PID" 2>/dev/null; }
trap 'stop_server' EXIT

{
  echo "# Server engine comparison"
  echo
  echo "- date: $(date -u +%Y-%m-%dT%H:%MZ)  commit: $(git rev-parse --short HEAD 2>/dev/null || echo unknown)"
  echo "- cpus: $(nproc)  wrk threads: $THREADS  duration per run: $DURATION  epoll workers: $WORKERS"
  echo "- workload: POST /v1/chat, mock provider, every request a cache hit (so this measures the server engine, not a model)"
  echo
  echo "| engine | connections | requests/sec | p50 | p99 | max | errors |"
  echo "|---|---|---|---|---|---|---|"
} > "$OUT"

for backend in httplib epoll; do
  for c in $CONNS; do
    start_server "$backend" || exit 1
    # one warm-up request so the cache is filled before measuring
    curl -s -o /dev/null -H 'Authorization: Bearer lg_live_testkey' -H 'Content-Type: application/json' \
      -d '{"model":"mock","messages":[{"role":"user","content":"hello"}]}' "http://127.0.0.1:${PORT}/v1/chat"
    echo "=== $backend c=$c ===" >> "$RAW"
    wrk -t"$THREADS" -c"$c" -d"$DURATION" --latency -s tools/post.lua "http://127.0.0.1:${PORT}/v1/chat" > "bench-results/tmp-wrk.txt" 2>&1
    cat "bench-results/tmp-wrk.txt" >> "$RAW"
    rps=$(awk '/Requests\/sec/ {print $2}' bench-results/tmp-wrk.txt)
    p50=$(awk '$1=="50%" {print $2}' bench-results/tmp-wrk.txt)
    p99=$(awk '$1=="99%" {print $2}' bench-results/tmp-wrk.txt)
    mx=$(awk '/^ +Latency/ {print $4}' bench-results/tmp-wrk.txt)
    errs=""
    grep -q "Socket errors" bench-results/tmp-wrk.txt && errs="$(grep 'Socket errors' bench-results/tmp-wrk.txt | sed 's/ *Socket errors: //')"
    grep -q "Non-2xx" bench-results/tmp-wrk.txt && errs="$errs non-2xx: $(awk '/Non-2xx/ {print $NF}' bench-results/tmp-wrk.txt)"
    [ -z "$errs" ] && errs="none"
    echo "| $backend | $c | ${rps:-?} | ${p50:-?} | ${p99:-?} | ${mx:-?} | $errs |" | tee -a "$OUT"
    stop_server
    sleep 1
  done
done
rm -f bench-results/tmp-wrk.txt
echo
echo "Table saved to $OUT  (raw wrk output: $RAW)"
