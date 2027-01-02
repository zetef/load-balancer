#!/bin/bash
# Final demo on localhost: 4 workers, failover, drain and disable, worker
# respawn, reload, graceful stop. Run from the repo root after make.
# In a terminal it waits for Enter between the scenes.
set -u
if ss -Htln | grep -E ':(8080|900[1-3]) '; then
    echo "port 8080 or 9001-9003 is taken, stop that program first" >&2
    exit 1
fi
TMP=$(mktemp -d /tmp/lb-demo.XXXXXX)
CONF=$TMP/lb.conf
LOG=$TMP/lb.log
sed 's/^workers .*/workers 4/; s/^algorithm .*/algorithm rr/' conf/demo.conf > "$CONF"
pids=()
LB=

cleanup() {
    [ -n "$LB" ] && kill -TERM "$LB" 2>/dev/null && wait "$LB" 2>/dev/null
    kill "${pids[@]}" 2>/dev/null
}
trap cleanup EXIT

scene() {
    [ -t 0 ] && read -rp "-- Enter: $1 "
    echo
    echo "== $1"
}

backend() {     # id [extra args]
    ./build/tests/backends/backend "$1" "900$1" "${@:2}" >/dev/null 2>&1 &
    pids[$1]=$!
}

stop_backend() {
    kill "${pids[$1]}"
    wait "${pids[$1]}" 2>/dev/null
}

hits() {        # n requests one after another, answers per backend
    local out failed=0
    out=$(for _ in $(seq "$1"); do curl -s -m 10 localhost:8080/ || echo FAILED; done)
    sort <<< "$out" | uniq -c
    failed=$(grep -c FAILED <<< "$out")
    echo "failed: $failed"
}

state() {       # backend state: wait at most 8 s
    for _ in $(seq 80); do
        ./lbctl -r show backends 2>/dev/null | grep -q "name=$1 .*state=$2" && return 0
        sleep 0.1
    done
    echo "$1 is not $2 after 8 s" >&2
    exit 1
}

slow() {        # one request in the background, says how it ended
    curl -s -m 10 -o "$TMP/slow" -w '%{exitcode} %{time_total}' localhost:8080/ > "$TMP/end" &
    SLOW=$!
    sleep 0.5
}

slow_end() {
    wait "$SLOW"
    echo "open request: curl exit and seconds: $(cat "$TMP/end") $(cat "$TMP/slow" 2>/dev/null)"
    rm -f "$TMP/slow"
}

for i in 1 2 3; do backend "$i"; done
./lb --worker-bin ./lb_worker "$CONF" > "$LOG" 2>&1 &
LB=$!
for i in 1 2 3; do state "web$i" UP; done

scene "1. master and 4 workers, one listening socket each"
ps -o pid,ppid,args --ppid "$LB" | cut -c1-70
ss -tln 'sport = :8080'
hits 60
./lbctl show stats

scene "2. web2 killed: no failed request, then DOWN"
stop_backend 2
hits 30
state web2 DOWN
./lbctl show backends

scene "3. drain lets the open request finish, disable cuts it"
backend 2 --delay 2000
state web2 UP
./lbctl disable web1
./lbctl disable web3
slow
./lbctl drain web2
slow_end
./lbctl enable web2
slow
./lbctl disable web2
slow_end
./lbctl enable web1
./lbctl enable web3

scene "4. kill -9 on a worker: the master starts another one"
kill -9 "$(pgrep -P "$LB" | head -1)"
hits 10
sleep 0.3
./lbctl show workers

scene "5. reload to leastconn, web2 answers in 2 s"
./lbctl enable web2
sed -i 's/^algorithm .*/algorithm leastconn/' "$CONF"
./lbctl reload
(for _ in $(seq 30); do curl -s -m 10 localhost:8080/ & sleep 0.05; done; wait) > "$TMP/lc"
sort "$TMP/lc" | uniq -c
./lbctl show backends

scene "6. SIGTERM with 6 requests open"
for i in 1 2 3; do stop_backend "$i"; backend "$i" --delay 1500; done
sleep 0.2
cpids=()
for _ in $(seq 6); do
    curl -s -m 10 localhost:8080/ >> "$TMP/drain" & cpids+=($!)
    sleep 0.05
done
kill -TERM "$LB"; wait "$LB"; echo "lb exit code $?"; LB=
wait "${cpids[@]}"
echo "answers during the drain: $(wc -l < "$TMP/drain") of 6"
ls /dev/shm/lb_shm 2>&1

echo
echo "== log: $LOG"
grep -E 'DOWN|UP ->|reload done|killed|restart|scheduler|drain|disabled|stopped|removed' "$LOG"
