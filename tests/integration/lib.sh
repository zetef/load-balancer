# Functiile comune ale testelor (C8); run.sh seteaza WORK, CONF, NET, CID.
# Un test ruleaza intr-un subshell cu set -e: die il opreste doar pe el.

now_ms() { date +%s%3N; }
iso()    { date -u +%Y-%m-%dT%H:%M:%S.%3NZ; }
iso_ms() { date -u -d "$1" +%s%3N; }

die() {
    echo "$*" >> "$WORK/why"
    exit 1
}

# o valoare masurata, ajunge in tabel
rec() { echo "$1=$2" >> "$WORK/measured"; }

# comportament cunoscut ca lipsa: nu trece drept ok, dar nici nu pica suita
todo() { echo "$*" >> "$WORK/todo"; }

assert_eq() { [ "$2" = "$3" ] || die "$1: got '$2', expected '$3'"; }
assert_le() { [ "$2" -le "$3" ] || die "$1: got $2, expected at most $3"; }
assert_ge() { [ "$2" -ge "$3" ] || die "$1: got $2, expected at least $3"; }

# wait_for <ms> <ce asteptam> <comanda...>: doar pentru o stare, niciodata pentru un assert
wait_for() {
    local limit=$1 what=$2 end
    shift 2
    end=$(($(now_ms) + limit))
    until "$@"; do
        [ "$(now_ms)" -lt "$end" ] || die "timeout after $limit ms: $what"
        sleep 0.05
    done
}

in_c() {        # serviciu comanda...
    local s=$1
    shift
    docker exec "${CID[$s]}" "$@"
}

ctl() { in_c lb lbctl "$@"; }

# field <linii key=value> <primul camp> <cheie>
field() {
    awk -v id="$2" -v k="$3=" '$1 == id { for (i = 1; i <= NF; i++)
        if (index($i, k) == 1) print substr($i, length(k) + 1) }' <<< "$1"
}

sum_field() {   # linii cheie
    awk -v k="$2=" '{ for (i = 1; i <= NF; i++)
        if (index($i, k) == 1) s += substr($i, length(k) + 1) } END { print s + 0 }' <<< "$1"
}

bk() {          # web2 state
    local out
    out=$(ctl -r show backends)
    field "$out" "name=$1" "$2"
}

stat_of() {     # web2 fails
    local out
    out=$(ctl -r show stats)
    field "$out" "name=$1" "$2"
}

generation() {
    local out
    out=$(ctl -r show stats)
    awk 'NR == 1 { sub(/.*generation=/, ""); print $1 }' <<< "$out"
}

worker() {      # 0 pid
    local out
    out=$(ctl -r show workers)
    field "$out" "worker=$1" "$2"
}

# logul LB-ului de la un moment incolo (ISO, UTC)
log_since() { docker logs --since "$1" "${CID[lb]}" 2>&1 | awk -v t="$1" '$1 >= t'; }

log_count() {   # moment regex
    local out
    out=$(log_since "$1")
    awk -v re="$2" '$0 ~ re { n++ } END { print n + 0 }' <<< "$out"
}

# ms de la momentul dat (ISO) pana la prima linie care se potriveste
log_ms() {      # moment regex [de unde citim logul]
    local out at
    out=$(log_since "${3:-$1}")
    at=$(awk -v re="$2" '$0 ~ re && !n++ { print $1 }' <<< "$out")
    [ -n "$at" ] || die "no log line matches: $2"
    echo $(($(iso_ms "$at") - $(iso_ms "$1")))
}

# predicate pentru wait_for: set -e nu functioneaza in conditii, deci || return 1
is_field() {    # web2 state DOWN
    local v
    v=$(bk "$1" "$2") || return 1
    [ "$v" = "$3" ]
}

logged() {      # moment regex [de cate ori]
    local n
    n=$(log_count "$1" "$2") || return 1
    [ "$n" -ge "${3:-1}" ]
}

active_le() {
    local out
    out=$(ctl -r show backends) || return 1
    [ "$(sum_field "$out" active)" -le "$1" ]
}

is_generation() { [ "$(generation)" = "$1" ]; }

lb_exited() { [ "$(docker inspect -f '{{.State.Status}}' "${CID[lb]}")" = exited ]; }

# ---- lab ----

backend_start() {       # nr; intarzierea vine din DELAY[nr]
    in_c "web$1" sh -c "
        pkill -9 -x backend
        while pgrep -x backend > /dev/null; do sleep 0.02; done
        setsid backend $1 9000 --bind 0.0.0.0 --delay ${DELAY[$1]:-0} > /dev/null 2>&1 &
        until ss -ltnH 'sport = :9000' | grep -q .; do sleep 0.02; done"
}

backend_kill() { in_c "web$1" pkill -9 -x backend; }

write_conf() {          # linii in plus
    cat > "$CONF/lb.conf" <<CONF_END
listen 0.0.0.0:8080
workers $WORKERS
algorithm $ALGO
health $INTERVAL $TIMEOUT $RISE $FALL
timeout connect $CONNECT
timeout idle $IDLE
admin_socket /tmp/lb.sock
backend web1 $NET.11:9000
backend web2 $NET.12:9000
backend web3 $NET.13:9000
CONF_END
    local l
    for l in "$@"; do
        echo "$l" >> "$CONF/lb.conf"
    done
}

lb_ready() {
    local out
    [ "$(log_count "$LB_START" 'listening on')" -ge "$WORKERS" ] || return 1
    out=$(ctl -r show backends) || return 1
    [ "$(grep -c ' state=UP ' <<< "$out")" -eq 3 ]
}

# starea cunoscuta de la care porneste fiecare test, oricum l-a lasat cel dinainte
setup() {
    local s i pids=()
    for s in web1 web2 web3 web4 client1; do
        case $(docker inspect -f '{{.State.Status}}' "${CID[$s]}") in
        paused) docker unpause "${CID[$s]}" > /dev/null ;;
        exited) docker start "${CID[$s]}" > /dev/null ;;
        esac
    done
    docker stop -t 20 "${CID[lb]}" > /dev/null
    for i in 1 2 3; do
        backend_start "$i" &
        pids+=($!)
    done
    for i in "${pids[@]}"; do
        wait "$i"
    done
    write_conf
    LB_START=$(iso)
    docker start "${CID[lb]}" > /dev/null
    wait_for 10000 "LB ready" lb_ready
}

# la sfarsitul fiecarui test: nimic scapat, niciun worker cazut, oprire curata
finish() {
    local out
    wait_for 3000 "active_conns back to $ACTIVE_MAX" active_le "$ACTIVE_MAX"
    out=$(ctl -r show workers)
    assert_eq "worker restarts" "$(sum_field "$out" restarts)" "$RESTARTS"
    docker stop -t 20 "${CID[lb]}" > /dev/null
    assert_eq "LB exit code" "$(docker inspect -f '{{.State.ExitCode}}' "${CID[lb]}")" 0
}

# ---- clienti ----

hits() {        # client n [in paralel]: raspunsurile, cate unul pe linie
    in_c "$1" sh -c "seq $2 | xargs -P ${3:-1} -I{} curl -s -m 10 $URL || true"
}

count() {       # raspunsuri nr_backend
    awk -v b="backend $2" '$0 == b { n++ } END { print n + 0 }' <<< "$1"
}

lines() { awk 'NF { n++ } END { print n + 0 }' <<< "$1"; }

one() {         # client: "<cod curl> <ms> <raspuns>"
    in_c "$1" sh -c "s=\$(date +%s%3N); b=\$(curl -s -m 30 $URL); rc=\$?
        echo \$rc \$((\$(date +%s%3N) - s)) \$b"
}

slow_start() {  # client: o cerere lunga, in fundal
    one "$1" > "$WORK/slow" &
    SLOW_PID=$!
}

slow_wait() {
    wait "$SLOW_PID"
    read -r SLOW_RC SLOW_MS SLOW_BODY < "$WORK/slow"
}

# cereri una dupa alta pana la loop_stop: "<inceput ms> <cod curl> <ms> <raspuns>"
loop_start() {
    in_c client1 rm -f /tmp/stop
    in_c client1 sh -c "n=0; while [ ! -e /tmp/stop ] && [ \$n -lt 2000 ]; do
        s=\$(date +%s%3N); b=\$(curl -s -m 10 $URL); rc=\$?
        echo \$s \$rc \$((\$(date +%s%3N) - s)) \$b
        n=\$((n + 1)); sleep 0.03; done" > "$WORK/loop" &
    LOOP_PID=$!
}

loop_stop() {
    in_c client1 touch /tmp/stop
    wait "$LOOP_PID"
    LOOP_ALL=$(awk 'END { print NR }' "$WORK/loop")
    LOOP_FAILED=$(loop_failed_after 0)
    LOOP_MAX=$(awk '$3 > m { m = $3 } END { print m + 0 }' "$WORK/loop")
    assert_ge "requests in the loop" "$LOOP_ALL" 10
}

loop_failed_after() {   # ms
    awk -v t="$1" '$1 >= t && ($2 != 0 || $4 != "backend") { n++ } END { print n + 0 }' "$WORK/loop"
}
