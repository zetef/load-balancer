#!/bin/bash
# D10 experiment 5, capacity. Needs a quiet laptop.
#   experiments/capacity.sh workers     1, 2, 4 workers, 12 backends, 200 connections (NFR-3)
#   experiments/capacity.sh sources     1, 2, 4 loadgens with 50 each, 2 workers, 6 backends (NFR-4)
#   experiments/capacity.sh clients     1000 connections and a slow client, 1 worker (NFR-1)
#   experiments/capacity.sh latency     through the LB against direct to web1, 1 worker, 3 backends (NFR-8)
#   experiments/capacity.sh bulk        one download of MIB=100, direct and through the LB, 1 worker (NFR-9)
# TIME=30 RUNS=3 (bulk 5): seconds and runs of a row. Every run stays in build/lab/.
set -euo pipefail
cd "$(dirname "$0")/.."
PART=${1:-} TIME=${TIME:-30}
RUNS=${RUNS:-$([ "$PART" = bulk ] && echo 5 || echo 3)}
OUT=../build/lab
LB=172.28.0.10:8080
URL=http://$LB/
export LAB_CONF=$OUT LB_CPUS=4 LC_ALL=C
# own cores for each group, the SMT siblings of 0-3 stay free
export LB_CPUSET=${LB_CPUSET:-0-3} WEB_CPUSET=${WEB_CPUSET:-4-5,14-15} LOAD_CPUSET=${LOAD_CPUSET:-6-9,16-19}

die() { echo "$*" >&2; exit 1; }
on() { docker compose exec -T "$@"; }

conf() {        # workers, backends per web
    echo "listen 0.0.0.0:8080"
    echo "workers $1"
    echo "algorithm rr"
    for w in 1 2 3; do
        for p in $(seq "$2"); do echo "backend web$w-$p 172.28.0.1$w:$((8999 + p))"; done
    done
    [ "$PART" != bulk ] || echo "backend big 172.28.0.14:9000"
    echo "health 1000 300 2 2"
    echo "timeout connect 500"
    echo "timeout idle 30000"
    echo "admin_socket /tmp/lb.sock"
}
start() {       # backends per web: a new lab with 4 loadgens
    PER_WEB=$1
    mkdir -p "$OUT"
    rm -f "$OUT/$PART".*
    conf 1 "$PER_WEB" > "$OUT/lb.conf"
    docker compose down -t 2 > /dev/null 2>&1
    docker compose up -d --build --wait --scale loadgen=4 > "$OUT/up.log" 2>&1 || { tail -20 "$OUT/up.log" >&2; exit 1; }
    for w in 1 2 3; do
        for p in $(seq 2 "$PER_WEB"); do on -d web$w backend $w $((8999 + p)) --bind 0.0.0.0; done
    done
    SINCE=$(date -u +%Y-%m-%dT%H:%M:%S.%3N)   # before this some backends were not started yet
}
restart_lb() {  # workers
    conf "$1" "$PER_WEB" > "$OUT/lb.conf"
    docker compose restart -t 2 lb > /dev/null 2>&1
    for _ in $(seq 50); do
        [ "$(on lb lbctl -r show backends 2> /dev/null | grep -c ' state=UP ')" = "$(grep -c ^backend "$OUT/lb.conf")" ] && return
        sleep 0.2
    done
    die "the backends are not UP"
}

cores() { awk '/^cpu[0-9]/ { b = $2 + $3 + $4 + $7 + $8; print substr($1, 4), b, b + $5 + $6 }' /proc/stat; }
busy() {        # cpuset: how much of it was used, 100 = one CPU
    awk -v set="$1" '
        BEGIN {
            n = split(set, part, ",")
            for (i = 1; i <= n; i++) {
                split(part[i], r, "-")
                for (c = r[1]; c <= (r[2] == "" ? r[1] : r[2]); c++) want[c]
            }
        }
        !($1 in want) { next }
        FNR == NR { b[$1] = $2; t[$1] = $3; next }
        { sum += ($2 - b[$1]) / ($3 - t[$1]) }
        END { printf "%.0f", 100 * sum }' "$OUT/cores.0" "$OUT/cores.1"
}
time_wait() { on "$1" ss -s | grep -o 'timewait [0-9]*' | cut -d' ' -f2; }
overflows() {   # containers: full backlogs of their listeners
    for s in "$@"; do on "$s" nstat -az TcpExtListenOverflows; done | awk '/ListenOverflows/ { n += $2 } END { print n }'
}

wrk() {         # loadgens, threads, connections of each, seconds, output
    local i pids=()
    for i in $(seq "$1"); do
        on --index "$i" loadgen wrk -t"$2" -c"$3" -d"$4s" -s /usr/local/share/report.lua "$URL" > "$5.$i" &
        pids+=($!)
    done
    for i in "${pids[@]}"; do wait "$i"; done
}
# one run: req/s of all loadgens, worst p50 and p99, errors, CPU of the 3 groups,
# overflows, failed connects of the LB, conntrack entries in the LB container,
# TIME_WAIT in the LB and in the first loadgen, overflows of the LB alone
run() {         # row, loadgens, threads, connections
    local o l tw
    wrk "$2" "$3" "$4" 2 "$OUT/warm"
    l=$(overflows lb) o=$(overflows web1 web2 web3)
    cores > "$OUT/cores.0"
    wrk "$2" "$3" "$4" "$TIME" "$OUT/$PART.$1.$ROUND"
    cores > "$OUT/cores.1"
    tw="$(time_wait lb) $(time_wait loadgen)"
    l=$(($(overflows lb) - l)) o=$(($(overflows web1 web2 web3) - o))
    echo "$(cat "$OUT/$PART.$1.$ROUND".* | awk '/^RESULT/ { n += $2; if ($3 > a) a = $3; if ($4 > b) b = $4; e += $5 } END { print n, a, b, e }')" \
        "$(busy "$LB_CPUSET") $(busy "$WEB_CPUSET") $(busy "$LOAD_CPUSET")" \
        "$((l + o))" \
        "$(on lb lbctl -r show stats | grep -o 'fails=[0-9]*' | awk -F= '{ n += $2 } END { print n }')" \
        "$(on lb cat /proc/sys/net/netfilter/nf_conntrack_count) $tw $l" >> "$OUT/$PART.$1.runs"
}
mid() { sort -n "$OUT/$PART.$1.runs" | sed -n "$(((RUNS + 1) / 2))p" | cut -d' ' -f"$2"; }
med() { cut -d' ' -f"$2" "$OUT/$PART.$1.runs" | sort -n | sed -n "$(((RUNS + 1) / 2))p"; }     # of that column alone
ratio() { awk -v a="$(mid "$1" 1)" -v b="$(mid "$2" 1)" 'BEGIN { printf "%.2f", a / b }'; }
header() {
    echo "| $1 | Req/s | min - max | Against the first | p50 ms | p99 ms | LB CPU % | Backends CPU % | loadgen CPU % | Errors | Overflows | Failed connects | Conntrack | TIME_WAIT lb | TIME_WAIT loadgen |"
    echo "|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|"
}
row() {         # text, row, first row: the median run, errors of all the runs
    echo "| $1 | $(mid "$2" 1) | $(sort -n "$OUT/$PART.$2.runs" | awk 'NR == 1 { a = $1 } END { print a " - " $1 }') | $(ratio "$2" "$3")x |" \
        "$(mid "$2" 2) | $(mid "$2" 3) | $(mid "$2" 5) | $(mid "$2" 6) | $(mid "$2" 7) |" \
        "$(awk '{ e += $4; o += $8; f += $9; if ($10 > c) c = $10 } END { print e " | " o " | " f " | " c }' "$OUT/$PART.$2.runs") |" \
        "$(mid "$2" 11) | $(mid "$2" 12) |"
}
verdict() {     # name, value, at least
    awk -v n="$1" -v v="$2" -v t="$3" 'BEGIN { print n ": " v ", target " t ": " (v + 0 >= t + 0 ? "met" : "NOT met") }'
}
at_most() {     # name, value, at most
    awk -v n="$1" -v v="$2" -v t="$3" 'BEGIN { print n ": " v ", at most " t ": " (v + 0 <= t + 0 ? "met" : "NOT met") }'
}

### clients
# one byte per second until /tmp/end is there, then the end of the request; prints bytes and answer
slow_client() {
    on client2 bash -c 'rm -f /tmp/end
        exec 3<> /dev/tcp/'${LB/:/\/}'
        printf "GET / HTTP/1.0\r\nX: " >&3
        while [ ! -e /tmp/end ]; do printf a >&3; n=$((n + 1)); sleep 1; done
        printf "\r\n\r\n" >&3
        echo "$n $(tail -1 <&3)"' > "$OUT/clients.slow.$ROUND" &
    SLOW=$!
}
# a test backend serves one client at a time: no others to the one that has the slow client.
# One more is drained, 17 backends would not fit in conntrack
drain_slow() {
    local b=
    for _ in $(seq 50); do
        b=$(on lb lbctl -r show backends | awk '/ active=1$/ { sub("name=", "", $1); print $1 }')
        [ -z "$b" ] || break
        sleep 0.1
    done
    [ -n "$b" ] || die "the slow client has no backend"
    on lb lbctl drain "$b" > /dev/null
    on lb lbctl drain "$([ "$b" = web3-6 ] && echo web2-6 || echo web3-6)" > /dev/null
    [ "$(on lb lbctl -r show backends | grep -c ' state=UP ')" = 16 ] || die "not 16 backends UP"
}
# a curl every 100 ms, each in the background: start, curl code, connect s, total s
curls() {
    on client1 sh -c 'rm -f /tmp/stop; while [ ! -e /tmp/stop ]; do
        curl -s -o /dev/null -m 10 -w "$(date +%s.%N) %{exitcode} %{time_connect} %{time_total}\n" '"$URL"' &
        sleep 0.1; done; wait' > "$OUT/clients.curl.$ROUND" &
    CURLS=$!
}
curl_row() {    # the curls started while wrk was measured
    awk -v a="$(stat -c %.Y "$OUT/cores.0")" -v b="$(stat -c %.Y "$OUT/cores.1")" '$1 >= a && $1 <= b' \
        "$OUT/clients.curl.$ROUND" | sort -n -k4 > "$OUT/clients.during.$ROUND"
    awk -v r="$ROUND" -v slow="$(cat "$OUT/clients.slow.$ROUND")" '
        { t[NR] = $4 * 1000; c = $3 * 1000; bad += $2 != 0; late += $4 > 0.1 }
        END { printf "| %d | %d | %d | %.1f | %.1f | %.1f | %d | %s |\n", r, NR, bad, t[int((NR + 1) / 2)], t[NR], c, late, slow }' \
        "$OUT/clients.during.$ROUND"
}

### bulk
get() {         # url: MB/s of one download, checks the size too
    local out
    out=$(on --index 1 loadgen curl -sf -o /dev/null -w '%{size_download} %{speed_download}' "$1") || die "curl $1 failed"
    [ "${out% *}" = $((MIB << 20)) ] || die "short body: $out"
    awk -v b="${out#* }" 'BEGIN { printf "%.0f\n", b / 1e6 }'
}
spread() { sort -n "$1" | awk '{ v[NR] = $1 } END { print v[int((NR + 1) / 2)] " | " v[1] " - " v[NR] }'; }

trap 'docker compose down -t 2 > /dev/null 2>&1' EXIT
case $PART in
workers)
    start 4
    for ROUND in $(seq "$RUNS"); do
        for n in 1 2 4; do restart_lb $n; run $n 1 4 200; done
        restart_lb 4; run 4x2 2 4 100      # is one wrk enough for 4 workers?
    done
    header "Workers, loadgens x connections"
    row "1, 1 x 200" 1 1
    row "2, 1 x 200" 2 1
    row "4, 1 x 200" 4 1
    row "4, 2 x 100" 4x2 1
    verdict "NFR-3, 2 workers" "$(ratio 2 1)" 1.6
    verdict "NFR-3, 4 workers" "$(ratio 4 1)" 2.5
    ;;
sources)
    start 2
    for ROUND in $(seq "$RUNS"); do
        restart_lb 2
        for n in 1 2 4; do run $n $n 2 50; done
    done
    header "Loadgens x connections"
    for n in 1 2 4; do row "$n x 50" $n 1; done
    verdict "NFR-4, 4 loadgens against 1" "$(ratio 4 1)" 1
    ;;
clients)
    export LB_NOFILE=4096
    start 6
    for ROUND in $(seq "$RUNS"); do
        restart_lb 1
        slow_client
        drain_slow
        curls
        run 1000 1 4 1000
        on client1 touch /tmp/stop
        wait $CURLS
        kill -0 $SLOW || die "the slow client did not stay connected"
        on client2 touch /tmp/end
        wait $SLOW
        curl_row >> "$OUT/clients.rows"
    done
    header "Loadgens x connections"
    row "1 x 1000" 1000 1000
    echo "| Run | curls | Failed | p50 ms | Slowest ms | its connect ms | Over 100 ms | Slow client: bytes, answer |"
    echo "|---|---|---|---|---|---|---|---|"
    cat "$OUT/clients.rows"
    echo "overflows of the LB in each run: $(cut -d' ' -f13 "$OUT/clients.1000.runs" | xargs)"
    at_most "NFR-1, errors in all the runs" "$(awk '{ e += $4 } END { print e }' "$OUT/clients.1000.runs")" 0
    at_most "NFR-1, slowest curl in ms" "$(awk -F' [|] ' '$5 > m { m = $5 } END { print m }' "$OUT/clients.rows")" 100
    ;;
latency)
    start 1
    for ROUND in $(seq "$RUNS"); do
        restart_lb 1
        for c in 100 50 1; do       # 100 is the target, the others explain it and run 1/3 of the time
            t=$((c > 1 ? 2 : 1)) s=$((c == 100 ? TIME : TIME / 3))
            URL=http://172.28.0.11:9000/; TIME=$s run direct$c 1 $t $c
            URL=http://$LB/; TIME=$s run lb$c 1 $t $c
        done
    done
    header "Connections"
    for c in 100 50 1; do
        row "$c, direct" direct$c direct$c
        row "$c, LB" lb$c direct$c
    done
    for c in 100 50 1; do
        for q in "p50 2 0.5" "p99 3 2"; do
            read -r name col max <<< "$q"
            d=$(med direct$c "$col") l=$(med lb$c "$col")
            at_most "NFR-8, $c connections, $name $l - $d ms" "$(awk -v a="$l" -v b="$d" 'BEGIN { printf "%.2f", a - b }')" "$max"
        done
    done
    ;;
bulk)
    export COMPOSE_PROFILES=bulk MIB=${MIB:-100}
    start 0
    restart_lb 1
    get http://172.28.0.14:9000/ > "$OUT/warm"
    get "$URL" >> "$OUT/warm"
    for ROUND in $(seq "$RUNS"); do
        get http://172.28.0.14:9000/ >> "$OUT/bulk.direct"
        get "$URL" >> "$OUT/bulk.lb"
    done
    echo "| $MIB MiB, $RUNS runs | MB/s | min - max |"
    echo "|---|---|---|"
    echo "| direct | $(spread "$OUT/bulk.direct") |"
    echo "| LB | $(spread "$OUT/bulk.lb") |"
    verdict "NFR-9, LB in % of direct" "$(spread "$OUT/bulk.lb" | awk -v d="$(spread "$OUT/bulk.direct" | cut -d' ' -f1)" '{ printf "%.0f", 100 * $1 / d }')" 70
    ;;
*)
    sed -n '2,8p' experiments/capacity.sh >&2
    exit 2
    ;;
esac
[ "$PART" = bulk ] || grep -h 'Socket errors' "$OUT/$PART".*.[0-9].[0-9] || echo "no socket errors"
docker compose logs --no-log-prefix lb | awk -v t="$SINCE" '$1 >= t && / (WARN|ERROR) /' | cut -d' ' -f2- | sort | uniq -c | sort -rn | head -5
