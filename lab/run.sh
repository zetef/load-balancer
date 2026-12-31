#!/bin/bash
# D10 experiments 1-2 on the compose lab. Run from lab/.
set -u
cd "$(dirname "$0")"
LB=172.28.0.10:8080
trap 'sed -i "s/^algorithm .*/algorithm rr/" lb.conf; docker compose down -t 2 >/dev/null 2>&1' EXIT

hits() {        # n sequential requests from the client container
    docker compose exec -T client1 sh -c \
        "for i in \$(seq $1); do curl -s -m 5 $LB/; done" | sort | uniq -c
}

dump() {
    docker compose exec -T lb timeout 1.2 stub_worker 2>/dev/null | sed -n '2,5p'
}

sed -i 's/^algorithm .*/algorithm rr/' lb.conf
mkdir -p ../build/lab
WEB2_DELAY=0 docker compose up -d --build --wait > ../build/lab/up.log 2>&1 || { tail -20 ../build/lab/up.log >&2; exit 1; }
sleep 3
echo "== experiment 1: rr"
hits 30
echo "-- web2 stopped (container gone, connect times out, health check -> DOWN)"
docker compose stop web2 >/dev/null 2>&1
hits 30
sleep 2; dump
docker compose start web2 >/dev/null 2>&1; sleep 3
echo "-- web2 back"
hits 30

echo "== experiment 2: leastconn, web2 answers after 2 s"
WEB2_DELAY=2000 docker compose up -d web2 >/dev/null 2>&1
sed -i 's/^algorithm .*/algorithm leastconn/' lb.conf
sleep 3
docker compose kill -s HUP lb >/dev/null 2>&1; sleep 0.5
docker compose exec -T client1 sh -c \
    "for i in \$(seq 30); do curl -s -m 10 $LB/ & sleep 0.05; done; wait" | sort | uniq -c
sleep 1; dump
echo "== lb log"
docker compose logs --no-log-prefix lb | grep -E 'hc:|reload:|scheduler' | tail -8
