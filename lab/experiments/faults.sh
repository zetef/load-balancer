#!/bin/bash
# D10 experiment 4: web2 is lost in three ways, with one request every 100 ms from client1.
# Requests, LB log and packets of each fault stay in build/lab/.
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=../build/lab
LOST=5          # seconds without web2
mkdir -p "$OUT"
export LAB_CONF=$OUT
{ sed 's/^algorithm .*/algorithm rr/; s/^timeout idle .*/timeout idle 2000/' lb.conf; echo "log_level debug"; } > "$OUT/lb.conf"
trap 'docker compose unpause > /dev/null 2>&1 || true; docker compose down -t 2 > /dev/null 2>&1' EXIT
docker compose up -d --build --wait > "$OUT/up.log" 2>&1 || { tail -20 "$OUT/up.log" >&2; exit 1; }
WEB2=$(docker compose ps -q web2)

now() { date -u +%Y-%m-%dT%H:%M:%S.%3NZ; }
ms() { date -d "$1" +%s%3N; }
lb_log() { docker compose logs --no-log-prefix lb | awk -v t="$1" '$1 >= t'; }     # since $1
fails() { docker compose exec -T lb lbctl -r show stats | grep 'name=web2 ' | grep -o 'fails=[0-9]*' | cut -d= -f2; }
all_up() {
    for _ in $(seq 50); do
        [ "$(docker compose exec -T lb lbctl -r show backends 2> /dev/null | grep -c ' state=UP ')" = 3 ] && return
        sleep 0.2
    done
    echo "the backends are not UP" >&2
    exit 1
}
after() {       # since what: ms until that line in the log
    local at
    at=$(lb_log "$1" | grep -m1 -- "$2" | cut -d' ' -f1) || true
    [ -n "$at" ] && echo $(($(ms "$at") - $(ms "$1"))) || echo -
}
sniff() {       # service filter file
    docker compose exec -T "$1" tcpdump -nni eth0 -l "$2" > "$OUT/$3" 2> /dev/null &
}

# every request in the background, so a slow one does not hold the next: start, curl code, ms, answer
load() {
    docker compose exec -T client1 sh -c 'rm -f /tmp/stop; while [ ! -e /tmp/stop ]; do
        (s=$(date +%s%3N); b=$(curl -s -m 10 172.28.0.10:8080/); rc=$?
         echo "$s $rc $(($(date +%s%3N) - s)) $b") &
        sleep 0.1; done; wait' > "$OUT/$1.load" &
    LOAD=$!
}

# from the moment web2 is lost until 1 s after it is UP again
fault() {       # name, command that loses web2, command that brings it back
    local t0 t1 before
    all_up
    before=$(fails)
    sniff lb "arp or host 172.28.0.12" "$1.packets"
    load "$1"
    sleep 1
    t0=$(now)
    $2 > /dev/null 2>&1
    [ "$1" != stopped ] || t0=$(docker inspect -f '{{.State.FinishedAt}}' "$WEB2" | sed 's/\(\....\).*/\1Z/')
    sleep $LOST
    t1=$(now)
    $3 > /dev/null 2>&1
    all_up
    sleep 1
    docker compose exec -T client1 touch /tmp/stop
    wait $LOAD
    docker compose exec -T lb pkill tcpdump
    lb_log "$t0" > "$OUT/$1.log"
    awk -v a="$(ms "$t0")" -v name="$1" -v down="$(after "$t0" 'web2 .* -> DOWN')" \
        -v up="$(after "$t1" 'web2 .* -> UP')" -v pf=$(($(fails) - before)) '
        $1 >= a { n++; if ($2) bad++; else if ($3 > max) max = $3 }
        END { printf "| %s | %d | %d | %d | %s | %s | %d |\n", name, n, bad, max, down, up, pf }' "$OUT/$1.load"
}

sniff web1 "tcp dst port 9000 and tcp[tcpflags] & tcp-syn != 0" web1.packets
echo "| web2 is | Requests | Failed | Slowest answer ms | DOWN after ms | UP after ms | passive_failures |"
echo "|---|---|---|---|---|---|---|"
fault killed  "docker compose exec -T web2 pkill -9 -x backend" "docker compose restart -t 1 web2"
fault stopped "docker compose stop -t 1 web2"                   "docker compose start web2"
fault paused  "docker compose pause web2"                       "docker compose unpause web2"

for f in killed stopped paused; do
    echo "== $f, lb log"
    grep web2 "$OUT/$f.log" | cut -d' ' -f2- | sed 's/\[[0-9]*\]//g; s/worker[0-9]/worker/; s/ (ok [0-9]*, fail .*//; s/  */ /g' | sort | uniq -c | sort -rn
done
echo "== who connects to web1"
awk '{ sub(/\.[0-9]+$/, "", $3); print $3 }' "$OUT/web1.packets" | sort | uniq -c
