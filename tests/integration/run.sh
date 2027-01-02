#!/usr/bin/env bash
# C8: testele de integrare pe lab-ul Docker. Planul de teste e in README.md.
#   run.sh [-n rulari] [test...]     run.sh -l = lista
#   LBTEST_ID=1 run.sh ...           al doilea lab, in paralel cu primul
#   KEEP=1                           lasa lab-ul pornit la sfarsit
set -euo pipefail
cd "$(dirname "$0")"
. ./lib.sh

# valorile din lb.conf; toate limitele de timp se calculeaza din ele
WORKERS=2 ALGO=rr IDLE=30000
INTERVAL=${INTERVAL:-500} TIMEOUT=${TIMEOUT:-200} RISE=${RISE:-2} FALL=${FALL:-2}
CONNECT=${CONNECT:-500} MARGIN=${MARGIN:-500}
REFUSED_MS=$((FALL * INTERVAL + MARGIN))                   # refuzul vine imediat, fara timeout
DOWN_MS=$((FALL * INTERVAL + TIMEOUT + MARGIN))
UP_MS=$((RISE * INTERVAL + TIMEOUT + MARGIN))
RESPAWN_MS=2000                                             # NFR-6
DRAIN_MS=$(awk '/define LB_DRAIN_MS/ { print $3 }' ../../include/worker.h)

declare -A CID IDS WANT DELAY=()
TESTS=()
FINISH=1 RESTARTS=0 ACTIVE_MAX=0

def() {         # nume "ID-uri" "ce asteptam"
    TESTS+=("$1")
    IDS[$1]=$2
    WANT[$1]=$3
}

# ---- algoritmi ----

def rr "FR-3" "30 requests, 10 per backend, +-1 per worker"
test_rr() {
    local out i n
    setup
    out=$(hits client1 30)
    assert_eq "answers" "$(lines "$out")" 30
    for i in 1 2 3; do
        n=$(count "$out" "$i")
        rec "web$i" "$n"
        assert_ge "web$i" "$n" $((10 - WORKERS))
        assert_le "web$i" "$n" $((10 + WORKERS))
    done
}

def leastconn "FR-3" "60 requests, 20 at a time: slow web2 gets at most half of its rr share (20)"
test_leastconn() {
    local out i
    ALGO=leastconn DELAY[2]=500
    setup
    out=$(hits client1 60 20)
    assert_eq "answers" "$(lines "$out")" 60
    for i in 1 2 3; do
        rec "web$i" "$(count "$out" "$i")"
    done
    assert_le "web2" "$(count "$out" 2)" 10
}

def iphash "FR-3" "each of 3 clients always gets the same backend"
test_iphash() {
    local out c
    ALGO=iphash
    setup
    for c in client1 client2 client3; do
        out=$(hits "$c" 10)
        assert_eq "$c answers" "$(lines "$out")" 10
        assert_eq "$c distinct backends" "$(sort -u <<< "$out" | wc -l)" 1
    done
}

# ---- backend-uri cazute ----

def fault_refused "FR-4 FR-5 NFR-5" "process killed: DOWN in fall x interval, 0 failed requests, UP after restart"
test_fault_refused() {
    local t0 out fails ms
    setup
    loop_start
    t0=$(iso)
    backend_kill 2
    wait_for $((DOWN_MS + 2000)) "web2 DOWN" is_field web2 state DOWN
    ms=$(log_ms "$t0" 'WARN .* web2 .* -> DOWN')
    rec down_ms "$ms"
    assert_le "detection" "$ms" "$REFUSED_MS"

    fails=$(stat_of web2 fails)
    rec passive_failures "$fails"
    assert_ge "passive failures of web2" "$fails" 1
    out=$(hits client2 30)
    assert_eq "answers without web2" "$(lines "$out")" 30
    assert_eq "answers from web2" "$(count "$out" 2)" 0
    assert_eq "attempts on web2 after DOWN" "$(stat_of web2 fails)" "$fails"

    t0=$(iso)
    backend_start 2
    wait_for $((UP_MS + 2000)) "web2 UP" is_field web2 state UP
    ms=$(log_ms "$t0" 'web2 .* -> UP')
    rec up_ms "$ms"
    assert_le "recovery" "$ms" "$UP_MS"
    out=$(hits client2 9)
    assert_ge "web2 serves again" "$(count "$out" 2)" 1

    loop_stop
    rec requests "$LOOP_ALL"
    rec failed "$LOOP_FAILED"
    assert_eq "failed requests" "$LOOP_FAILED" 0
}

def fault_stopped "FR-4 FR-5 NFR-5" "container stopped: DOWN in fall x interval + timeout, 0 failed requests, at most one connect timeout of delay"
test_fault_stopped() {
    local before t0 ms
    setup
    loop_start
    before=$(iso)
    docker stop -t 1 "${CID[web2]}" > /dev/null
    t0=$(docker inspect -f '{{.State.FinishedAt}}' "${CID[web2]}")
    wait_for $((DOWN_MS + 2000)) "web2 DOWN" is_field web2 state DOWN
    ms=$(log_ms "$t0" 'web2 .* -> DOWN' "$before")
    rec down_ms "$ms"
    assert_le "detection" "$ms" "$DOWN_MS"

    docker start "${CID[web2]}" > /dev/null
    backend_start 2
    wait_for $((UP_MS + 2000)) "web2 UP" is_field web2 state UP
    loop_stop
    rec requests "$LOOP_ALL"
    rec failed "$LOOP_FAILED"
    rec max_ms "$LOOP_MAX"
    assert_eq "failed requests" "$LOOP_FAILED" 0
    assert_le "slowest request" "$LOOP_MAX" $((CONNECT + MARGIN))
}

def fault_paused "FR-5" "container paused: health check keeps it UP; idle timeout closes the client"
test_fault_paused() {
    local t0 out hung fails
    IDLE=2000
    setup
    docker pause "${CID[web2]}" > /dev/null
    t0=$(iso)
    # 6 cereri, 2 workeri: un worker primeste cel putin 3, deci una ajunge la web2
    out=$(in_c client1 sh -c "for i in 1 2 3 4 5 6; do
        curl -s -m $(((IDLE + MARGIN * 3) / 1000)) -o /dev/null -w '%{exitcode}\n' $URL & done; wait")
    # nu e un sleep de noroc: fereastra in care un DOWN gresit ar fi aparut
    while [ "$(now_ms)" -lt $(($(iso_ms "$t0") + DOWN_MS)) ]; do
        sleep 0.05
    done
    assert_eq "DOWN lines while paused" "$(log_count "$t0" 'web2 .* -> DOWN')" 0
    assert_eq "health of web2 while paused" "$(bk web2 health)" UP
    hung=$(awk '$1 == 28 { n++ } END { print n + 0 }' <<< "$out")
    fails=$(stat_of web2 fails)
    rec hung "$hung"
    rec passive_failures "$fails"
    assert_eq "clients left hanging" "$hung" 0
    assert_ge "passive failures of web2" "$fails" 1
    docker unpause "${CID[web2]}" > /dev/null
    out=$(hits client1 9)
    assert_ge "web2 serves again" "$(count "$out" 2)" 1
}

def all_down "FR-5" "3 dead backends: client closed after at most 3 attempts, LB survives"
test_all_down() {
    local i rc ms body worst=0
    setup
    for i in 1 2 3; do
        backend_kill "$i"
    done
    for i in 1 2 3 4 5; do
        read -r rc ms body <<< "$(one client1)"
        [ "$rc" -ne 0 ] || die "got '$body' with all backends dead"
        [ "$ms" -le "$worst" ] || worst=$ms
    done
    rec max_ms "$worst"
    assert_le "time to close" "$worst" $((3 * CONNECT + MARGIN))
    for i in 1 2 3; do
        backend_start "$i"
    done
    for i in 1 2 3; do
        wait_for $((UP_MS + 2000)) "web$i UP" is_field "web$i" state UP
    done
    assert_eq "answers after recovery" "$(lines "$(hits client1 30)")" 30
}

# ---- lbctl, reload ----

def admin "FR-6" "stats add up to 30; disabled web1 gets 0 of 30; enable shows the real health"
test_admin() {
    local out rc=0
    setup
    out=$(hits client1 30)
    out=$(ctl -r show stats)
    assert_eq "sum of total" "$(sum_field "$out" total)" 30

    ctl disable web1 > /dev/null
    assert_eq "state" "$(bk web1 state)" DISABLED
    out=$(hits client1 30)
    assert_eq "answers" "$(lines "$out")" 30
    assert_eq "answers from disabled web1" "$(count "$out" 1)" 0

    backend_kill 1
    wait_for $((DOWN_MS + 2000)) "web1 health DOWN" is_field web1 health DOWN
    assert_eq "state of dead web1" "$(bk web1 state)" DISABLED
    out=$(ctl enable web1)
    assert_eq "enable of dead web1" "$out" "OK name=web1 state=DOWN health=DOWN"
    backend_start 1
    wait_for $((UP_MS + 2000)) "web1 UP" is_field web1 state UP
    assert_ge "web1 serves again" "$(count "$(hits client1 9)" 1)" 1

    ctl disable nosuch 2> /dev/null || rc=$?
    assert_eq "lbctl exit code for an unknown name" "$rc" 1
}

def drain "FR-6" "open request on drained web1 completes, no new ones, active falls to 0"
test_drain() {
    local out
    DELAY[1]=2500
    setup
    ctl disable web2 > /dev/null
    ctl disable web3 > /dev/null
    slow_start client1
    wait_for 2000 "request open on web1" is_field web1 active 1
    ctl enable web2 > /dev/null
    ctl enable web3 > /dev/null
    ctl drain web1 > /dev/null
    out=$(hits client2 10)
    assert_eq "answers" "$(lines "$out")" 10
    assert_eq "new requests on web1" "$(count "$out" 1)" 0
    assert_eq "state" "$(bk web1 state)" DRAIN
    assert_eq "active during drain" "$(bk web1 active)" 1
    slow_wait
    assert_eq "open request" "$SLOW_RC $SLOW_BODY" "0 backend 1"
    wait_for 2000 "active 0" is_field web1 active 0
}

def disable "FR-6" "open request on disabled web1 is cut within a second, the others go on"
test_disable() {
    local out t0
    DELAY[1]=4000
    setup
    ctl disable web2 > /dev/null
    ctl disable web3 > /dev/null
    slow_start client1
    wait_for 2000 "request open on web1" is_field web1 active 1
    ctl enable web2 > /dev/null
    ctl enable web3 > /dev/null
    t0=$(now_ms)
    ctl disable web1 > /dev/null
    wait_for 2000 "active 0" is_field web1 active 0
    rec cut_ms $(($(now_ms) - t0))
    assert_le "time to cut" $(($(now_ms) - t0)) $((500 + MARGIN))
    slow_wait
    assert_eq "curl exit code of the cut request (52: no answer)" "$SLOW_RC" 52
    out=$(hits client2 10)
    assert_eq "answers" "$(lines "$out")" 10
    assert_eq "new requests on web1" "$(count "$out" 1)" 0
}

def reload "FR-7" "SIGHUP adds web4, lbctl reload removes web1; same master and workers"
test_reload() {
    local out started pids
    setup
    started=$(docker inspect -f '{{.State.StartedAt}}' "${CID[lb]}")
    pids="$(worker 0 pid) $(worker 1 pid)"
    backend_start 4
    write_conf "backend web4 $NET.14:9000"
    docker kill -s HUP "${CID[lb]}" > /dev/null
    wait_for 2000 "generation 2" is_generation 2
    out=$(hits client1 40)
    assert_eq "answers" "$(lines "$out")" 40
    rec web4 "$(count "$out" 4)"
    assert_ge "web4" "$(count "$out" 4)" $((10 - WORKERS))

    sed '/^backend web1 /d' "$CONF/lb.conf" > "$WORK/conf.new"
    cat "$WORK/conf.new" > "$CONF/lb.conf"
    assert_eq "lbctl reload" "$(ctl reload)" "OK generation=3"
    out=$(hits client1 30)
    assert_eq "answers" "$(lines "$out")" 30
    assert_eq "removed web1" "$(count "$out" 1)" 0
    assert_eq "worker pids" "$(worker 0 pid) $(worker 1 pid)" "$pids"
    assert_eq "master start time" "$(docker inspect -f '{{.State.StartedAt}}' "${CID[lb]}")" "$started"
}

def reload_bad "FR-7 FR-10" "broken config: ERROR with file:line, generation unchanged, traffic goes on"
test_reload_bad() {
    local t0 out line rc=0
    setup
    write_conf "bogus 1"
    line=$(wc -l < "$CONF/lb.conf")
    t0=$(iso)
    docker kill -s HUP "${CID[lb]}" > /dev/null
    wait_for 2000 "reload error in the log" logged "$t0" "ERROR .*lb.conf:$line: unknown directive"
    out=$(ctl reload 2>&1) || rc=$?
    assert_eq "lbctl reload exit code" "$rc" 1
    assert_eq "lbctl reload" "$out" "lbctl: /etc/lb/lb.conf:$line: unknown directive 'bogus'"
    assert_eq "generation" "$(generation)" 1
    assert_eq "answers" "$(lines "$(hits client1 30)")" 30
}

# ---- workeri cazuti ----

def respawn "FR-8 NFR-6" "kill -9 on a worker: new pid within 2 s, at most the open request fails"
test_respawn() {
    local pid new t0 ms
    # ramane de decis cu contractul (vezi crash_open): cel mult conexiunea deschisa atunci
    RESTARTS=1 ACTIVE_MAX=1
    setup
    loop_start
    pid=$(worker 0 pid)
    t0=$(iso)
    in_c lb kill -9 "$pid"
    wait_for $((RESPAWN_MS + 1000)) "worker 0 listening again" logged "$t0" 'worker0.* listening on'
    ms=$(log_ms "$t0" 'worker0.* listening on')
    rec respawn_ms "$ms"
    assert_le "respawn" "$ms" "$RESPAWN_MS"
    new=$(worker 0 pid)
    [ "$new" != "$pid" ] || die "same pid $pid after kill -9"
    rec pid "$pid->$new"
    assert_eq "answers after respawn" "$(lines "$(hits client2 30)")" 30
    loop_stop
    rec requests "$LOOP_ALL"
    rec failed "$LOOP_FAILED"
    assert_le "failed requests" "$LOOP_FAILED" 1
    assert_eq "failed after respawn" "$(loop_failed_after $(($(iso_ms "$t0") + ms)))" 0
}

def worker_term "FR-9" "SIGTERM on each of 4 workers under load: all of them drain, at most 1% of the requests cut"
test_worker_term() {
    local c i t0 all failed pids=()
    WORKERS=4 RESTARTS=4
    setup
    for c in client1 client2 client3; do
        in_c "$c" rm -f /tmp/stop
        in_c "$c" sh -c "for i in \$(seq 20); do
            while [ ! -e /tmp/stop ]; do
                curl -s -m 10 -o /dev/null -w '%{exitcode}\n' $URL
            done & done; wait" > "$WORK/term.$c" &
        pids+=($!)
    done
    for i in 0 1 2 3; do
        sleep 0.5       # trafic pe toti 4 intre doua semnale
        t0=$(iso)
        in_c lb kill -TERM "$(worker "$i" pid)"
        wait_for 7000 "worker $i drained" logged "$t0" "worker$i.* drained, exiting"
        wait_for 3000 "worker $i listening again" logged "$t0" "worker$i.* listening on"
    done
    for c in client1 client2 client3; do
        in_c "$c" touch /tmp/stop
    done
    for i in "${pids[@]}"; do
        wait "$i"
    done
    all=$(cat "$WORK"/term.* | wc -l)
    failed=$(cat "$WORK"/term.* | awk '$1 != 0 { n++ } END { print n + 0 }')
    rec requests "$all"
    rec failed "$failed"
    # reset la connect, send sau recv: socketul inchis; 52 (inchis fara raspuns) sau 28 ar fi un bug
    assert_eq "other curl codes" "$(cat "$WORK"/term.* | awk '!/^(0|7|55|56)$/' | sort -u | paste -sd,)" ""
    assert_ge "requests" "$all" 500
    assert_le "failed requests" $((failed * 100)) "$all"
}

def crash_open "FR-8 NFR-2" "kill -9 on a worker with an open request: active_conns back to 0 (contract decision)"
test_crash_open() {
    local i t0 out
    RESTARTS=1 ACTIVE_MAX=1
    DELAY=([1]=3000 [2]=3000 [3]=3000)
    setup
    slow_start client1
    wait_for 2000 "open request" not active_le 0
    out=$(ctl -r show workers)
    i=$(awk '/ active=1 / { sub(/worker=/, "", $1); print $1 }' <<< "$out")
    t0=$(iso)
    in_c lb kill -9 "$(worker "$i" pid)"
    slow_wait
    [ "$SLOW_RC" -ne 0 ] || die "request survived the death of its worker"
    wait_for $((RESPAWN_MS + 1000)) "worker $i listening again" logged "$t0" "worker$i.* listening on"
    out=$(ctl -r show backends)
    rec active_left "$(sum_field "$out" active)"
    if [ "$(sum_field "$out" active)" -ne 0 ]; then
        todo "active_conns keeps the connections of a killed worker (decide with lb_shm.h)"
    fi
}

def robust_mutex "NFR-2" "lock holder dies: next reload recovers (EOWNERDEAD), table intact"
test_robust_mutex() {
    local t0 rc=0
    setup
    t0=$(iso)
    in_c lb stub_worker --lock-and-die > /dev/null 2>&1 || rc=$?
    assert_eq "stub exit code" "$rc" 1
    assert_eq "lbctl reload" "$(ctl reload)" "OK generation=2"
    assert_eq "EOWNERDEAD lines" "$(log_count "$t0" 'WARN .*EOWNERDEAD')" 1
    assert_eq "backends UP" "$(ctl -r show backends | awk '/ state=UP / { n++ } END { print n + 0 }')" 3
    assert_eq "answers" "$(lines "$(hits client1 30)")" 30
}

# ---- oprire ----

def stop_graceful "FR-9" "SIGTERM: open request completes, new ones refused, exit code 0"
test_stop_graceful() {
    local t0 rc rest
    FINISH=0 DELAY=([1]=2000 [2]=2000 [3]=2000)
    setup
    slow_start client1
    wait_for 2000 "open request" not active_le 0
    t0=$(iso)
    docker kill -s TERM "${CID[lb]}" > /dev/null
    wait_for 2000 "both workers draining" logged "$t0" 'worker[0-9]+.* draining' "$WORKERS"
    read -r rc rest <<< "$(one client2)"
    assert_eq "curl code for a new request (7 = refused)" "$rc" 7
    slow_wait
    assert_eq "open request" "$SLOW_RC ${SLOW_BODY% *}" "0 backend"
    wait_for $((DRAIN_MS + MARGIN)) "LB exit" lb_exited
    assert_eq "LB exit code" "$(docker inspect -f '{{.State.ExitCode}}' "${CID[lb]}")" 0
    assert_eq "shm removed" "$(log_count "$t0" 'shm /lb_shm removed')" 1
    rec stop_ms "$(log_ms "$t0" 'shm /lb_shm removed')"
}

def stop_deadline "FR-9" "request longer than the drain: cut at the 5 s deadline, exit code 0"
test_stop_deadline() {
    local t0 ms
    FINISH=0 DELAY=([1]=20000 [2]=20000 [3]=20000)
    setup
    slow_start client1
    wait_for 2000 "open request" not active_le 0
    t0=$(iso)
    docker kill -s TERM "${CID[lb]}" > /dev/null
    slow_wait
    [ "$SLOW_RC" -ne 0 ] || die "a 20 s request finished during a $DRAIN_MS ms drain"
    wait_for $((DRAIN_MS + 2000)) "LB exit" lb_exited
    ms=$(log_ms "$t0" 'shm /lb_shm removed')
    rec stop_ms "$ms"
    assert_ge "drain" "$ms" "$DRAIN_MS"
    assert_le "drain" "$ms" $((DRAIN_MS + MARGIN))
    assert_eq "LB exit code" "$(docker inspect -f '{{.State.ExitCode}}' "${CID[lb]}")" 0
}

# ---- scurgeri ----

# minimul din 5 citiri: un health check in curs tine un fd deschis o clipa, un leak ramane
fds() {
    in_c lb sh -c 'for p in 1 $(pgrep -x lb_worker); do
        for i in 1 2 3 4 5; do ls /proc/$p/fd | wc -l; sleep 0.05; done | sort -n | sed -n 1p
    done' | paste -sd' '
}

def load "NFR-2 NFR-7" "600 requests, 5 reloads, 10 lbctl: every request counted, same open fds as before"
test_load() {
    local before out c i pids=()
    setup
    before=$(fds)
    for c in client1 client2 client3; do
        hits "$c" 200 10 > "$WORK/load.$c" &
        pids+=($!)
    done
    for i in 1 2 3 4 5; do
        ctl reload > /dev/null
        ctl show stats > /dev/null
        ctl show workers > /dev/null
    done
    for i in "${pids[@]}"; do
        wait "$i"
    done
    assert_eq "answers" "$(cat "$WORK"/load.* | wc -l)" 600
    wait_for 3000 "active 0" active_le 0
    out=$(ctl -r show stats)
    assert_eq "sum of total" "$(sum_field "$out" total)" 600
    assert_eq "generation" "$(generation)" 6
    rec fds "${before// /,}"
    assert_eq "open fds (master, workers)" "$(fds)" "$before"
}

# doar la cerere: dovada ca o greseala chiar pica si ca lab-ul se strange
test_selftest_fail() { setup; assert_eq "deliberate failure" 1 2; }
IDS[selftest_fail]=- WANT[selftest_fail]="always fails"

not() { ! "$@"; }

# ---- rularea ----

run_test() {
    local t=$1 t0 rc status measured why=""
    rm -f "$WORK/why" "$WORK/todo"
    : > "$WORK/measured"
    t0=$(now_ms)
    # nu in if sau ||: acolo set -e nu ar mai opri testul la prima greseala
    set +e
    (
        set -eE         # E: trap-ul ERR se vede si in functii
        trap 'echo "line $LINENO: $BASH_COMMAND" >> "$WORK/why"' ERR
        "test_$t"
        if [ "$FINISH" = 1 ]; then
            finish
        fi
    )
    rc=$?
    set -e
    N=$((N + 1))
    measured=$(paste -sd' ' "$WORK/measured")
    if [ "$rc" -ne 0 ]; then
        status="not ok" why=$(sed -n 1p "$WORK/why" 2> /dev/null) FAILED=$((FAILED + 1))
        docker logs "${CID[lb]}" > "$ART/lb.$t.$N.log" 2>&1
        cp "$WORK/loop" "$ART/loop.$t.$N" 2> /dev/null || true
    elif [ -s "$WORK/todo" ]; then
        status="todo" why=$(sed -n 1p "$WORK/todo") TODO=$((TODO + 1))
    else
        status="ok" OK=$((OK + 1))
    fi
    printf '%-6s %2d %-14s [%s] %s ms%s%s\n' "$status" "$N" "$t" "${IDS[$t]}" "$(($(now_ms) - t0))" \
        "${measured:+  $measured}" "${why:+  # $why}"
    printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$t" "${IDS[$t]}" "${WANT[$t]}" "$status" "$measured" "$why" >> "$ART/results.tsv"
}

cleanup() {
    local rc=$?
    trap - EXIT
    set +e
    if [ "$UP" = 1 ]; then
        "${COMPOSE[@]}" logs --no-color > "$ART/compose.log" 2>&1
        if [ -n "${KEEP:-}" ]; then
            echo "lab left running, stop it with: docker compose -p $PROJECT down"
            exit "$rc"
        fi
        "${COMPOSE[@]}" unpause > /dev/null 2>&1
        "${COMPOSE[@]}" down -v --remove-orphans -t 3 > /dev/null 2>&1
    fi
    rm -rf "$WORK"
    exit "$rc"
}

RUNS=1
while getopts "n:l" opt; do
    case $opt in
    n) RUNS=$OPTARG ;;
    l) for t in "${TESTS[@]}"; do printf '%-14s %-16s %s\n' "$t" "${IDS[$t]}" "${WANT[$t]}"; done; exit 0 ;;
    *) exit 2 ;;
    esac
done
shift $((OPTIND - 1))
[ $# -eq 0 ] || TESTS=("$@")
for t in "${TESTS[@]}"; do
    declare -F "test_$t" > /dev/null || { echo "no such test: $t (run.sh -l)" >&2; exit 2; }
done

ID=${LBTEST_ID:-0}
PROJECT=lbtest$ID
NET=172.28.$((100 + ID))
URL=http://$NET.10:8080/
ART=../../build/itest/$PROJECT
rm -rf "$ART"
mkdir -p "$ART"
WORK=$(mktemp -d)
CONF=$WORK/conf
mkdir "$CONF"
chmod 755 "$WORK" "$CONF"
export LBTEST_NET=$NET LBTEST_CONF=$CONF LBTEST_ID=$ID
COMPOSE=(docker compose -p "$PROJECT" -f compose.yaml)
UP=0 N=0 OK=0 FAILED=0 TODO=0
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

write_conf
# --force-rm: altfel o eroare de compilare lasa in urma containerul de build
if ! docker build --force-rm -t "lb-lab-test:$ID" -f ../../lab/Dockerfile ../.. > "$ART/build.log" 2>&1; then
    tail -20 "$ART/build.log" >&2
    exit 1
fi
UP=1
if ! "${COMPOSE[@]}" up -d > "$ART/up.log" 2>&1; then
    tail -5 "$ART/up.log" >&2
    exit 1
fi
for s in lb web1 web2 web3 web4 client1 client2 client3; do
    CID[$s]=$("${COMPOSE[@]}" ps -aq "$s")
done

for ((r = 1; r <= RUNS; r++)); do
    for t in "${TESTS[@]}"; do
        run_test "$t"
    done
done
echo "$OK ok, $FAILED not ok, $TODO todo; details in build/itest/$PROJECT"
[ "$FAILED" -eq 0 ]
