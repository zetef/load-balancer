#!/bin/bash
# D8: MB/s for one big download, direct and through the LB (1 worker), median of
# RUNS. Uses the build of the last bench/run.sh, same cores as there.
#   MIB=1024 RUNS=3 HEADER=1 bench/bulk.sh "label"
set -euo pipefail
LABEL=${1:-lb} MIB=${MIB:-1024} RUNS=${RUNS:-3}
SRC=$(cd "$(dirname "$0")" && pwd)/source.py
cd "$(dirname "$0")/../build/bench"
exec 9> lock
flock -n 9 || { echo "another benchmark is running" >&2; exit 1; }
PIDS=()
trap 'kill "${PIDS[@]}" 2> /dev/null || true; wait 2> /dev/null || true' EXIT
{
    echo "listen 127.0.0.1:18080"
    echo "workers 1"
    echo "algorithm rr"
    echo "backend big 127.0.0.1:19001"
    echo "health 1000 500 2 3"
    echo "timeout connect 1000"
    echo "timeout idle 30000"
    echo "admin_socket admin.sock"
} > bulk.conf
taskset -c 4-6 python3 "$SRC" 19001 "$MIB" 9>&- &
PIDS+=($!)
taskset -c 0-3 ./lb --worker-bin ./lb_worker bulk.conf > bulk.log 2>&1 9>&- &
PIDS+=($!) LB=$!
sleep 1.5
W=$(pgrep -P "$LB" lb_worker)

get() {     # port -> MB/s, checks the size too
    local out
    out=$(taskset -c 7-9 curl -sf -o /dev/null -w '%{size_download} %{speed_download}' "http://127.0.0.1:$1/")
    [ "${out% *}" = $((MIB << 20)) ] || { echo "short body: $out" >&2; exit 1; }
    awk -v b="${out#* }" 'BEGIN { printf "%.0f\n", b / 1e6 }'
}
ticks() { awk '{ print $14, $15 }' "/proc/$W/stat"; }    # user, system, 100 per second
mid() { sort -n "$1" | sed -n "$(((RUNS + 1) / 2))p"; }

for _ in $(seq "$RUNS"); do get 19001; done > bulk.direct
t0=$(ticks)
for _ in $(seq "$RUNS"); do get 18080; done > bulk.lb
CPU=$(echo "$t0 $(ticks)" | awk -v g="$(awk -v m="$MIB" -v r="$RUNS" 'BEGIN { print m * r / 1024 }')" \
    '{ printf "%.2f+%.2f", ($3 - $1) / 100 / g, ($4 - $2) / 100 / g }')
if [ -n "${HEADER:-}" ]; then
    echo "| Variant | Direct MB/s | LB MB/s | min - max | Worker CPU s per GiB (user+sys) |"
    echo "|---|---|---|---|---|"
fi
echo "| $LABEL | $(mid bulk.direct) | $(mid bulk.lb) | $(sort -n bulk.lb | sed -n '1p;$p' | paste -sd- | sed 's/-/ - /') | $CPU |"
