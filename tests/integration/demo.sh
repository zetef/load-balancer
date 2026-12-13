#!/bin/bash
# T2 demo on localhost: rr, one backend DOWN, reload to leastconn, drain.
# Run from the repo root after make.
set -u
CONF=$(mktemp /tmp/lb-demo.XXXXXX.conf)
LOG=$(mktemp /tmp/lb-demo.XXXXXX.log)
sed 's/^algorithm .*/algorithm rr/' conf/demo.conf > "$CONF"
pids=()

cleanup() {
    [ -n "${LB:-}" ] && kill -TERM "$LB" 2>/dev/null && wait "$LB" 2>/dev/null
    kill "${pids[@]}" 2>/dev/null
    rm -f "$CONF"
}
trap cleanup EXIT

backend() {     # id [extra args]
    ./build/tests/backends/backend "$1" "900$1" "${@:2}" >/dev/null 2>&1 &
    pids[$1]=$!
}

hits() {        # n requests in sequence, count per backend
    for _ in $(seq "$1"); do curl -s -m 5 localhost:8080/; done | sort | uniq -c
}

dump() {
    timeout 1.2 ./stub_worker 2>/dev/null | sed -n '2,5p'
}

for i in 1 2 3; do backend $i; done
./lb --worker-bin ./lb_worker "$CONF" > "$LOG" 2>&1 &
LB=$!
sleep 1.5
echo "== 1. rr, all UP (30 requests, 2 workers, one rr cursor each)"
hits 30

echo "== 2. web2 killed: failover at once, health check marks it DOWN"
kill "${pids[2]}"; wait "${pids[2]}" 2>/dev/null
hits 30
sleep 3
dump

echo "== 3. web2 back with --delay 2000, reload to leastconn (SIGHUP)"
backend 2 --delay 2000
sed -i 's/^algorithm rr/algorithm leastconn/' "$CONF"
sleep 3
kill -HUP "$LB"; sleep 0.5
for _ in $(seq 30); do curl -s -m 10 localhost:8080/ & sleep 0.05; done > /tmp/lb-demo.lc
sleep 4
sort /tmp/lb-demo.lc | uniq -c
rm -f /tmp/lb-demo.lc
dump

echo "== 4. 200 parallel requests, then active_conns must be 0"
seq 200 | xargs -P 50 -I{} curl -s -m 10 localhost:8080/ | sort | uniq -c
sleep 0.5
dump

echo "== 5. SIGTERM while requests are in flight: drain"
cpids=()
for _ in $(seq 6); do curl -s -m 10 localhost:8080/ >> /tmp/lb-demo.drain & cpids+=($!); done
sleep 0.3
kill -TERM "$LB"; wait "$LB"; LB=
wait "${cpids[@]}"
echo "answers during drain: $(wc -l < /tmp/lb-demo.drain) of 6"
rm -f /tmp/lb-demo.drain
echo "== master log: $LOG"
grep -E 'DOWN|UP ->|reload|scheduler|drain|stopped|removed' "$LOG"
