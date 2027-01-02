#!/bin/bash
# D8: syscalls per request in the worker, N requests from ab. Slow (ptrace), so
# never read req/s from this run. Uses the build of the last bench/run.sh.
#   N=10000 CONNS=10 bench/syscalls.sh
set -euo pipefail
N=${N:-10000} CONNS=${CONNS:-10}
cd "$(dirname "$0")/../build/bench"
PIDS=()
trap 'kill "${PIDS[@]}" 2> /dev/null || true; wait 2> /dev/null || true' EXIT
sed -i 's/^workers .*/workers 1/' lb.conf
grep '^backend' lb.conf | while read -r _ name addr; do echo "${name#web} ${addr#*:}"; done > backends
while read -r id port; do
    build/tests/backends/backend "$id" "$port" > /dev/null 2>&1 &
    PIDS+=($!)
done < backends
# -D: strace is the grandchild, so the worker stays the direct child of the master
printf '#!/bin/sh\nexec strace -D -c -o strace.out ./lb_worker "$@"\n' > traced
chmod +x traced
sleep 0.3
./lb --worker-bin ./traced lb.conf > lb.log 2>&1 &
LB=$!
PIDS+=($LB)
sleep 2
docker run --rm --network host lb-bench ab -q -n "$N" -c "$CONNS" http://127.0.0.1:18080/ | grep -E 'Complete|Failed'
kill -TERM $LB
wait $LB || true
sleep 0.5
awk -v n="$N" '$1 ~ /^[0-9]/ && $NF != "total" {
    calls = $4; if (calls / n >= 0.01) printf "%-14s %6.2f per request\n", $NF, calls / n; t += calls }
    END { printf "%-14s %6.2f per request\n", "total", t / n }' strace.out
