#!/bin/bash
# D10, OS limits: open files, listen backlog, TIME_WAIT. 1 worker.
# Every request (curl code, connect s, total s) and the LB logs stay in build/lab/.
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=../build/lab
LB=172.28.0.10:8080
mkdir -p "$OUT"
export LAB_CONF=$OUT
sed 's/^workers .*/workers 1/; s/^algorithm .*/algorithm rr/' lb.conf > "$OUT/lb.conf"
trap 'docker compose down -t 2 > /dev/null 2>&1' EXIT
docker compose build > "$OUT/up.log" 2>&1 || { tail -20 "$OUT/up.log" >&2; exit 1; }

die() { echo "$*" >&2; exit 1; }
on() { docker compose exec -T "$@"; }
now() { date -u +%Y-%m-%dT%H:%M:%S.%3NZ; }
errors() { grep -c -- "$2" "$OUT/$1.log" || true; }      # name, pattern
fails() { on lb lbctl -r show stats | grep -o 'fails=[0-9]*' | awk -F= '{ n += $2 } END { print n }'; }

start() {       # a new lab; the limits come from the environment
    docker compose down -t 2 > /dev/null 2>&1
    docker compose up -d --wait > "$OUT/up.log" 2>&1 || { tail -20 "$OUT/up.log" >&2; exit 1; }
    for _ in $(seq 50); do
        [ "$(on lb lbctl -r show backends 2> /dev/null | grep -c ' state=UP ')" = 3 ] && break
        sleep 0.2
    done
    [ "$(on lb lbctl -r show backends | grep -c ' state=UP ')" = 3 ] || die "the backends are not UP"
    W=$(on lb pgrep -x lb_worker)
}

burst() {       # name, number of clients, all at once
    on client1 sh -c 'for i in $(seq '"$2"'); do
        curl -s -o /dev/null -m 60 -w "%{exitcode} %{time_connect} %{time_total}\n" '$LB'/ &
        done; wait' > "$OUT/$1.load" &
    LOAD=$!
}
answered() { awk '$1 == 0 { n++ } END { print n + 0 }' "$OUT/$1.load"; }
slowest() { awk '$3 > max { max = $3 } END { printf "%.1f", max }' "$OUT/$1.load"; }

### open files
fd_row() {      # name, soft limit, clients
    local t fds waiting ticks
    on lb prlimit --pid "$W" --nofile="$2": > /dev/null     # only the soft one, so it can go up again
    t=$(now)
    burst "$1" "$3"
    sleep 1
    read -r fds waiting ticks < <(on lb sh -c '
        cpu() { awk "{ print \$14 + \$15 }" /proc/$0/stat; }
        fds=$(ls /proc/$0/fd | wc -l); waiting=$(ss -Hltn "sport = :8080" | awk "{ print \$2 }")
        a=$(cpu); sleep 3; echo $fds $waiting $(($(cpu) - a))' "$W")
    on lb prlimit --pid "$W" --nofile=256: > /dev/null
    wait $LOAD
    docker compose logs --no-log-prefix lb | awk -v t="$t" '$1 >= t' > "$OUT/$1.log"
    paused=$(errors "$1" "accept paused")
    emfile_a=$(errors "$1" "accept4: Too many open files")
    emfile_c=$(errors "$1" "connect web.: Too many open files")
    echo "| $2 | $3 | $fds | $waiting | $(answered "$1") | $(slowest "$1") | $((ticks / 3)) | $paused | $emfile_a | $emfile_c |"
    [ "$ticks" -lt 30 ] || die "$1: the worker spins"
    [ "$(on lb pgrep -x lb_worker)" = "$W" ] || die "$1: the worker did not survive"
    on client1 curl -s -m 5 $LB/ > /dev/null || die "$1: no answer after the limit went back up"
}

export WEB1_DELAY=150 WEB2_DELAY=150 WEB3_DELAY=150
LB_NOFILE=256 start
base=$(on lb sh -c "ls /proc/$W/fd | wc -l")
before=$(fails)
echo "== open files: the worker has $base when idle, $(docker compose logs --no-log-prefix lb | grep -o 'at most .*')"
echo "| Limit | Clients | Files open | Waiting in the backlog | Answered | Slowest s | Worker CPU % | accept paused | accept4 EMFILE | connect EMFILE |"
echo "|---|---|---|---|---|---|---|---|---|---|"
fd_row fd-start 256 300
[ "$paused" -gt 0 ] && [ "$(answered fd-start)" = 300 ] || die "fd-start: no pause or lost clients"
fd_row fd-accept $((base + 20)) 100
[ "$emfile_a" -gt 0 ] && [ "$(answered fd-accept)" = 100 ] || die "fd-accept: no EMFILE or lost clients"
fd_row fd-connect $((base + 21)) 100
[ "$emfile_c" -gt 0 ] || die "fd-connect: no EMFILE"
echo "passive_failures: +$(($(fails) - before))"
unset WEB1_DELAY WEB2_DELAY WEB3_DELAY

### backlog
overflows() { on lb nstat -az TcpExtListenOverflows | awk '/ListenOverflows/ { print $2 }'; }
LB_SOMAXCONN=16 start
before=$(overflows)
on lb kill -STOP "$W"
burst backlog 100
sleep 3
echo "== backlog 16, the worker is stopped for 3 s, 100 clients"
on lb ss -ltn "sport = :8080" | tee "$OUT/backlog.ss"
# full is one more than the limit
awk '/LISTEN/ { exit !($2 > $3) }' "$OUT/backlog.ss" || die "the backlog is not full"
echo "TcpExtListenOverflows: +$(($(overflows) - before))"
on lb kill -CONT "$W"
wait $LOAD
echo "answered: $(answered backlog), slowest $(slowest backlog) s"
[ "$(answered backlog)" = 100 ] || die "backlog: lost clients"
echo "connected after (s): clients"
awk '{ print int($2 + 0.5) }' "$OUT/backlog.load" | sort -n | uniq -c | awk '{ print $2 ": " $1 }'

### TIME_WAIT
tw() { on "$1" ss -Htan state time-wait "$2" | tee "$OUT/$1.time-wait" | wc -l; }
start
on loadgen wrk -t2 -c50 -d5s "http://$LB/" > "$OUT/time-wait.wrk"
echo "== TIME_WAIT after wrk: $(grep -o '[0-9]* requests in.*s,' "$OUT/time-wait.wrk")"
echo "| Where | Connection | TIME_WAIT |"
echo "|---|---|---|"
echo "| loadgen | wrk -> LB | $(tw loadgen "dport = :8080") |"
echo "| lb | wrk -> LB | $(tw lb "sport = :8080") |"
echo "| lb | LB -> backends | $(tw lb "dport = :9000") |"
for w in web1 web2 web3; do
    n=$(tw $w "sport = :9000")
    echo "| $w | LB -> backends | $n |"
    [ "$n" -gt 1000 ] || die "$w: TIME_WAIT is not on the backend"
done
