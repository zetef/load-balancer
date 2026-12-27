#!/usr/bin/env bash
# C8: scurgeri si race-uri (NFR-2, NFR-7), fiecare job in containerul lui Debian.
#   checks.sh [memcheck|asan|tsan...]     implicit toate trei, in paralel
#   DURATION=600 checks.sh memcheck       cat tine traficul, in secunde (implicit 60)
set -euo pipefail

declare -A WANT=(
    [memcheck]="0 errors, 0 bytes definitely lost, only std fds open at exit"
    [asan]="no ASan, UBSan or LeakSanitizer report"
    [tsan]="no TSan report"
)
DURATION=${DURATION:-60}

# ---- pe gazda: imaginea si containerele ----

outside() {
    local jobs=("$@") j art rc=0 pids=()
    [ $# -gt 0 ] || jobs=(memcheck asan tsan)
    for j in "${jobs[@]}"; do
        [ -n "${WANT[$j]:-}" ] || { echo "no such job: $j" >&2; exit 2; }
    done
    cd "$(dirname "$0")/../.."
    art=$PWD/build/checks
    mkdir -p "$art"
    if ! docker build --force-rm -t lb-checks -f tests/integration/checks.Dockerfile tests/integration > "$art/build.log" 2>&1; then
        tail -20 "$art/build.log" >&2
        exit 1
    fi
    trap 'docker rm -f "${NAMES[@]}" > /dev/null 2>&1 || true' EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM
    NAMES=()
    for j in "${jobs[@]}"; do
        rm -rf "${art:?}/$j"
        mkdir -p "$art/$j"
        NAMES+=("lb-checks-$j-$$")
        # seccomp: TSan isi opreste ASLR-ul cu personality(2), blocat implicit
        docker run --rm --init --name "lb-checks-$j-$$" --security-opt seccomp=unconfined \
            --user "$(id -u):$(id -g)" -e DURATION="$DURATION" \
            -v "$PWD:/src:ro" -v "$art/$j:/out" lb-checks \
            /src/tests/integration/checks.sh --inside "$j" > "$art/$j/job.log" 2>&1 &
        pids+=($!)
    done
    for j in "${!jobs[@]}"; do
        wait "${pids[$j]}" || rc=1
        if [ -s "$art/${jobs[$j]}/result" ]; then
            cat "$art/${jobs[$j]}/result"
        else
            echo "not ok ${jobs[$j]}: $(tail -1 "$art/${jobs[$j]}/job.log")"
        fi
    done
    echo "details in build/checks"
    return $rc
}

# ---- in container ----

fail() { echo "FAIL: $*"; WHY=${WHY:-$*}; }

wait_until() {      # secunde comanda...
    local end=$((SECONDS + $1))
    shift
    until "$@"; do
        [ $SECONDS -lt $end ] || { fail "timeout: $*"; return 1; }
        sleep 0.1
    done
}

ctl() { ./lbctl -s /tmp/lb.sock "$@"; }

shows() {           # backends|stats|workers regex
    local out
    out=$(ctl -r show "$1" 2> /dev/null) || return 1
    grep -Eq "$2" <<< "$out"
}

idle() {
    local out
    out=$(ctl -r show backends) || return 1
    ! grep -Eq ' active=[^0]' <<< "$out"
}

backend() {
    build/tests/backends/backend "$1" "900$1" --delay "${2:-0}" > /dev/null 2>&1 &
    BPID[$1]=$!
}

conf() {            # algoritm backend-uri...
    local i
    echo "listen 127.0.0.1:8080"
    echo "workers 2"
    echo "algorithm $1"
    echo "health 200 100 2 2"
    echo "timeout connect 500"
    echo "admin_socket /tmp/lb.sock"
    for i in "${@:2}"; do
        echo "backend b$i 127.0.0.1:900$i"
    done
}

fds() {             # minimul din 5 citiri: un health check in curs tine un fd deschis o clipa
    local p i
    for p in $LB $(pgrep -P "$LB"); do
        for i in 1 2 3 4 5; do
            ls "/proc/$p/fd" | wc -l
            sleep 0.05
        done | sort -n | sed -n 1p
    done | paste -sd,
}

scenario() {        # admin, reload, health si trafic, pana trec DURATION secunde
    local algos=(rr leastconn iphash) round=0 end=$((SECONDS + DURATION)) load w
    # respawn-ul cat nu e nimic deschis: active_conns ramas dupa kill -9 e alt test (crash_open)
    w=$(ctl -r show workers | sed -n 's/^worker=0 pid=\([0-9]*\).*/\1/p')
    kill -9 "$w"
    wait_until 20 shows workers 'worker=0 .* restarts=1' || return
    wait_until 20 eval '[ "$(grep -c "listening on" /out/lb.log)" -ge 3 ]' || return
    FDS=$(fds)

    wrk -t2 -c16 -d"$DURATION" --timeout 10s http://127.0.0.1:8080/ > /out/wrk.log 2>&1 &
    load=$!
    while [ $SECONDS -lt $end ]; do
        round=$((round + 1))
        ctl disable b1 && ctl show backends && ctl show stats && ctl show workers
        ctl enable b1 && ctl drain b2 && ctl enable b2
        ! ctl disable nosuch
        conf "${algos[round % 3]}" 1 2 3 4 > lb.conf
        ctl reload || fail "reload rejected a good config"
        kill -9 "${BPID[3]}"
        wait_until 10 shows backends 'name=b3 .*state=DOWN' || return
        backend 3
        wait_until 10 shows backends 'name=b3 .*state=UP' || return
        echo "bogus 1" >> lb.conf
        ! ctl reload || fail "reload accepted a broken config"
        conf "${algos[round % 3]}" 1 2 3 > lb.conf
        kill -HUP "$LB"
        wait_until 10 eval '! shows backends "name=b4 "' || return
    done > /out/scenario.log 2>&1
    wait "$load"
    ROUNDS=$round
    wait_until 10 idle || fail "active_conns not 0 after the load"
    [ "$(fds)" = "$FDS" ] || fail "open fds: $FDS before, $(fds) after"
}

inside() {
    local job=$1 san="" tool=() i rc=0 f body
    mkdir /tmp/w && cd /tmp/w
    cp -r /src/{Makefile,include,src,tools,tests} .
    case $job in
    asan) san="-fsanitize=address,undefined -fno-omit-frame-pointer" ;;
    tsan) san="-fsanitize=thread" ;;
    memcheck) tool=(valgrind --leak-check=full --track-fds=yes --trace-children=yes
                    --error-exitcode=99 --log-file=/out/vg.%p.log) ;;
    esac
    export ASAN_OPTIONS=abort_on_error=1:log_path=/out/report
    export UBSAN_OPTIONS=print_stacktrace=1:log_path=/out/report
    export TSAN_OPTIONS=log_path=/out/report
    make -j"$(nproc)" SAN="$san"

    declare -A BPID=()
    WHY="" ROUNDS=0 FDS=""
    for i in 1 2 3 4; do
        backend "$i"
    done
    conf rr 1 2 3 > lb.conf
    "${tool[@]}" ./lb --worker-bin ./lb_worker lb.conf 2> /out/lb.log &
    LB=$!
    set +e
    wait_until 30 eval '[ "$(grep -c "listening on" /out/lb.log)" -ge 2 ]' && scenario

    # o cerere deschisa in timpul opririi, ca sa treaca si prin drain
    for i in 1 2 3; do
        kill -9 "${BPID[$i]}"
        backend "$i" 1000
    done
    wait_until 10 eval '[ "$(ctl -r show backends | grep -c "state=UP")" = 3 ]'
    curl -s -m 20 http://127.0.0.1:8080/ > /out/last &
    f=$!
    wait_until 5 eval '! idle'
    kill -TERM "$LB"
    wait "$f"
    body=$(cat /out/last)
    [[ $body == backend* ]] || fail "open request lost in the drain: '$body'"
    wait "$LB" || rc=$?
    for f in /out/report*; do
        [ ! -e "$f" ] || fail "$(basename "$f"): $(grep -m1 -E 'ERROR|WARNING|runtime error' "$f")"
    done
    [ "$job" != memcheck ] || memcheck_logs
    [ "$rc" = 0 ] || fail "LB exit code $rc"
    [ ! -e /dev/shm/lb_shm ] || fail "shm region left behind"

    local reqs status=ok
    reqs=$(awk '/requests in/ { print $1 }' /out/wrk.log)
    [ "${reqs:-0}" -gt 0 ] || fail "no traffic"
    [ -z "$WHY" ] || status="not ok"
    printf '%-6s %-9s requests=%s rounds=%s fds=%s%s\n' "$status" "$job" "${reqs:-0}" "$ROUNDS" "$FDS" \
        "${WHY:+  # $WHY}" > /out/result
    printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$job" "NFR-2 NFR-7" "$DURATION s of load, admin, reload, faults: ${WANT[$job]}" \
        "$status" "requests=${reqs:-0} rounds=$ROUNDS" "$WHY" > /out/results.tsv
    [ -z "$WHY" ]
}

memcheck_logs() {   # master + 2 workeri ies normal; workerul omorat nu are raport
    local f n=0
    for f in /out/vg.*.log; do
        grep -q 'ERROR SUMMARY' "$f" || continue
        n=$((n + 1))
        grep -q 'ERROR SUMMARY: 0 errors' "$f" || fail "$(basename "$f"): $(grep -m1 'ERROR SUMMARY' "$f")"
        grep -Eq 'All heap blocks were freed|definitely lost: 0 bytes' "$f" || fail "$(basename "$f"): leak"
        grep -Eq 'FILE DESCRIPTORS: 3 open \(3 std\)' "$f" \
            || fail "$(basename "$f"): $(grep -m1 'FILE DESCRIPTORS' "$f")"
    done
    [ "$n" -eq 3 ] || fail "$n complete valgrind reports, expected 3"
}

if [ "${1:-}" = --inside ]; then
    inside "$2"
else
    outside "$@"
fi
