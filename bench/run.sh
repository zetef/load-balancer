#!/bin/bash
# D8 benchmark on localhost: one table row, the median of RUNS runs of wrk.
#   bench/run.sh "label"
# Change one variable at a time:
#   MODE=lb|direct  WORKERS=1  BACKENDS=3  CONNS=50  ALGO=rr
#   OPT=-O2  DEFS="-DRELAY_BUF=4096"           flags for the LB only, default: as in the Makefile
#   TIME=30  RUNS=3  WARM=5                    seconds, runs, warm-up
#   HEADER=1                                   also print the table header
# Every process has its own cores, so they don't fight for the same one.
set -euo pipefail

LABEL=${1:-lb}
MODE=${MODE:-lb} WORKERS=${WORKERS:-1} BACKENDS=${BACKENDS:-3} CONNS=${CONNS:-50} ALGO=${ALGO:-rr}
OPT=${OPT:-} DEFS=${DEFS:-} TIME=${TIME:-30} RUNS=${RUNS:-3} WARM=${WARM:-5}
LB_CPUS=${LB_CPUS:-0-3} BACK_CPUS=${BACK_CPUS:-4-6} LOAD_CPUS=${LOAD_CPUS:-7-9}
PORT=18080 BPORT=19000

ROOT=$(cd "$(dirname "$0")/.." && pwd)
W=$ROOT/build/bench
mkdir -p "$W"
cd "$W"
exec 9> lock
flock -n 9 || { echo "another benchmark is running" >&2; exit 1; }

# separate tree: make puts lb and lb_worker in the root of the repo
for d in src include tests tools Makefile; do ln -sfn "$ROOT/$d" "$d"; done
{ make -B -j8 SAN="$OPT" DEFS="$DEFS" lb lb_worker lbctl \
    && make -B SAN=-O2 build/tests/backends/backend; } > make.log 2>&1 || { tail -20 make.log >&2; exit 1; }
docker build -q -t lb-bench "$ROOT/bench" > docker.log 2>&1 || { cat docker.log >&2; exit 1; }

PIDS=()
cleanup() {
    [ ${#PIDS[@]} -eq 0 ] || kill "${PIDS[@]}" 2> /dev/null || true
    wait 2> /dev/null || true
}
trap cleanup EXIT

{
    echo "listen 127.0.0.1:$PORT"
    echo "workers $WORKERS"
    echo "algorithm $ALGO"
    for i in $(seq "$BACKENDS"); do echo "backend web$i 127.0.0.1:$((BPORT + i))"; done
    echo "health 1000 500 2 3"
    echo "timeout connect 1000"
    echo "timeout idle 30000"
    echo "admin_socket admin.sock"     # relative, lb.conf has no quoting for spaces
} > lb.conf
for i in $(seq "$BACKENDS"); do
    taskset -c "$BACK_CPUS" build/tests/backends/backend "$i" $((BPORT + i)) > /dev/null 2>&1 9>&- &
    PIDS+=($!)
done
sleep 0.3
TARGET=127.0.0.1:$((BPORT + 1))
if [ "$MODE" = lb ]; then
    TARGET=127.0.0.1:$PORT
    taskset -c "$LB_CPUS" ./lb --worker-bin ./lb_worker lb.conf > lb.log 2>&1 9>&- &
    PIDS+=($!) LB=$!
    sleep 1.5
fi
[ "$(curl -s -m 2 "http://$TARGET/" | cut -d' ' -f1)" = backend ] || { echo "$TARGET does not answer" >&2; exit 1; }

load() {    # seconds
    docker run --rm --network host --cpuset-cpus "$LOAD_CPUS" lb-bench \
        wrk -t3 -c"$CONNS" -d"$1s" -s /usr/local/share/report.lua "http://$TARGET/" | grep '^RESULT'
}
# user, system and softirq ticks. The TCP work on loopback runs in softirq, which
# the kernel counts per core and not per process.
cpu() {
    local p u=0 s=0 f
    for p in $(pgrep -P "$LB" lb_worker); do
        read -ra f < "/proc/$p/stat"
        u=$((u + f[13])) s=$((s + f[14]))
    done
    echo "$u $s $(awk -v r="$LB_CPUS" 'BEGIN { split(r, a, "-"); if (a[2] == "") a[2] = a[1] }
        /^cpu[0-9]/ { c = substr($1, 4) + 0; if (c >= a[1] && c <= a[2]) n += $8 } END { print n }' /proc/stat)"
}

load "$WARM" > /dev/null
[ "$MODE" = lb ] && c0=$(cpu)
for _ in $(seq "$RUNS"); do load "$TIME"; done > runs
CPU=-
if [ "$MODE" = lb ]; then
    # 100 ticks per second, so ticks / seconds = percent of one core
    CPU=$(echo "$c0 $(cpu)" | awk -v t=$((RUNS * TIME)) '{ printf "%.0f+%.0f+%.0f", ($4-$1)/t, ($5-$2)/t, ($6-$3)/t }')
fi

mid() { sort -n -k"$1,$1" runs | awk -v c="$1" -v m=$(((RUNS + 1) / 2)) 'NR == m { print $c }'; }
SPREAD=$(sort -n -k2,2 runs | awk 'NR == 1 { lo = $2 } { hi = $2 } END { printf "%.0f", (hi - lo) * 100 / hi }')
ERRORS=$(awk '{ s += $5 } END { print s }' runs)
if [ -n "${HEADER:-}" ]; then
    echo "| Variant | Workers | Conns | Req/s | p50 ms | p99 ms | LB CPU % (user+sys+softirq) | Spread % | Errors |"
    echo "|---|---|---|---|---|---|---|---|---|"
fi
[ "$MODE" = lb ] || WORKERS=-
echo "| $LABEL | $WORKERS | $CONNS | $(mid 2) | $(mid 3) | $(mid 4) | $CPU | $SPREAD | $ERRORS |"
[ "$SPREAD" -le 10 ] || echo "warning: spread over 10%, something else uses the machine" >&2
if [ "$MODE" = lb ] && grep -qE ' (WARN|ERROR) ' lb.log; then
    echo "warnings in lb.log:" >&2
    grep -E ' (WARN|ERROR) ' lb.log | cut -d' ' -f2- | sort | uniq -c | sort -rn | head -5 >&2
fi
