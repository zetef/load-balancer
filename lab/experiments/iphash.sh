#!/bin/bash
# D10 experiment 3: ip hash. 10 requests from each fixed client and from 5 loadgens.
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=../build/lab
mkdir -p "$OUT"
export LAB_CONF=$OUT
sed 's/^algorithm .*/algorithm iphash/' lb.conf > "$OUT/lb.conf"
trap 'docker compose down -t 2 > /dev/null 2>&1' EXIT
docker compose up -d --build --wait --scale loadgen=5 > "$OUT/up.log" 2>&1 || { tail -20 "$OUT/up.log" >&2; exit 1; }

up() { docker compose exec -T lb lbctl -r show backends 2> /dev/null | grep -c ' state=UP ' || true; }
for _ in $(seq 50); do [ "$(up)" = 3 ] && break; sleep 0.2; done
[ "$(up)" = 3 ] || { echo "the backends are not UP" >&2; exit 1; }

ask() {         # service index: its address, then 10 answers
    docker compose exec -T --index "$2" "$1" sh -c \
        'hostname -i; for i in $(seq 10); do curl -s -m 5 172.28.0.10:8080/ || echo failed; done' > "$OUT/$1-$2"
}
rm -f "$OUT"/client?-* "$OUT"/loadgen-*
PIDS=()
for c in client1 client2 client3; do ask $c 1 & PIDS+=($!); done
for i in 1 2 3 4 5; do ask loadgen $i & PIDS+=($!); done
for p in "${PIDS[@]}"; do wait "$p"; done

echo "| Client | Address | Answers |"
echo "|---|---|---|"
bad=0
for f in "$OUT"/client?-* "$OUT"/loadgen-*; do
    got=$(tail -n +2 "$f" | sort | uniq -c | awk '{ printf "%s%s x %s %s", s, $1, $2, $3; s = ", " }')
    echo "| $(basename "$f") | $(head -1 "$f") | $got |"
    [[ $got =~ ^10\ x\ backend\ [123]$ ]] || bad=1
done
[ $bad = 0 ] || { echo "a client got more than one backend" >&2; exit 1; }
