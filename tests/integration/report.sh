#!/usr/bin/env bash
# C8: tabelul pentru articol, din unul sau mai multe results.tsv:
#   report.sh build/itest/*/results.tsv build/checks/*/results.tsv
# Valorile masurate apar ca min-max peste toate rularile.
set -euo pipefail
awk -F'\t' '
!($1 in n) { order[++k] = $1; id[$1] = $2; want[$1] = $3 }
{
    n[$1]++
    if ($4 == "ok") ok[$1]++
    if ($4 == "todo") todo[$1]++
    if ($6 != "") why[$1] = $6
    m = split($5, kv, " ")
    for (i = 1; i <= m; i++) {
        eq = index(kv[i], "="); key = substr(kv[i], 1, eq - 1); v = substr(kv[i], eq + 1)
        if (v !~ /^[0-9]+$/) continue           # pid, liste de fd: raman in results.tsv
        if (!(($1, key) in lo)) {
            keys[$1] = keys[$1] " " key
            lo[$1, key] = hi[$1, key] = v
        }
        if (v + 0 < lo[$1, key] + 0) lo[$1, key] = v
        if (v + 0 > hi[$1, key] + 0) hi[$1, key] = v
    }
}
END {
    print "| Test | ID | Expected | Result | Measured |"
    print "|---|---|---|---|---|"
    for (j = 1; j <= k; j++) {
        t = order[j]
        if (ok[t] == n[t]) res = "ok " n[t] "/" n[t]
        else if (ok[t] + todo[t] == n[t]) res = "todo: " why[t]
        else res = "**not ok " n[t] - ok[t] - todo[t] "/" n[t] "**: " why[t]
        out = ""; c = split(keys[t], ks, " ")
        for (i = 1; i <= c; i++) {
            a = lo[t, ks[i]]; b = hi[t, ks[i]]
            out = out (i > 1 ? ", " : "") ks[i] " " (a == b ? a : a "-" b)
        }
        printf "| %s | %s | %s | %s | %s |\n", t, id[t], want[t], res, out
    }
}' "$@"
