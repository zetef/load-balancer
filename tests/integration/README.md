# Integration tests (C8)

Needs Docker with compose. Nothing runs on the host itself: no host ports, no host shm, and the
lab started from `lab/` is not touched.

```bash
tests/integration/run.sh                    # all scenarios, about a minute
tests/integration/run.sh fault_refused      # one scenario; run.sh -l lists them
tests/integration/run.sh -n 20 respawn      # repeated
LBTEST_ID=1 tests/integration/run.sh drain  # a second lab next to the first one (0-9)
KEEP=1 tests/integration/run.sh rr          # keep the lab up afterwards

tests/integration/checks.sh                 # memcheck, ASan, TSan in parallel, 60 s of load each
DURATION=600 tests/integration/checks.sh memcheck       # the 10 minutes of NFR-7

tests/integration/report.sh build/itest/*/results.tsv build/checks/*/results.tsv   # Markdown table
```

Result lines are `ok`, `not ok` or `todo`. `todo` is a gap we know about and have not closed yet: it is
printed, it does not fail the run, and it turns into `ok` by itself once the code is there.
Exit code 1 if any line is `not ok`. After a failure the LB log of that test is in
`build/itest/lbtest<ID>/`. The last result table is in [RESULTS.md](RESULTS.md).

## Lab

`compose.yaml` uses the image from `lab/Dockerfile`, project `lbtest<ID>`, network
`172.28.<100+ID>.0/24`: lb `.10`, web1-4 `.11-.14`, client1-3 `.21-.23`.

- The web containers only sleep. The test starts the `backend` process in them, so it can kill the
  process and keep the container (and its IP) alive: that is the ECONNREFUSED case.
- lb has no `init`: the master is PID 1, and the stop tests show that it handles SIGTERM as PID 1.
- Every test starts by restarting everything it uses and waiting for 3 UP backends, so the order
  of the tests does not matter.

## Bounds

Computed in `run.sh` from the config it writes; each can be set from the environment.

| Name | Formula | Default |
|---|---|---|
| health | `INTERVAL` / `TIMEOUT` / `RISE` / `FALL` | 500 ms / 200 ms / 2 / 2 |
| DOWN, process killed | fall x interval + margin | 1500 ms |
| DOWN, container stopped | fall x interval + timeout + margin | 1700 ms |
| UP again | rise x interval + timeout + margin | 1700 ms |
| slowest request during a fault | one connect timeout (500 ms) + margin | 1000 ms |
| respawn | NFR-6 | 2000 ms |
| drain | `LB_DRAIN_MS` in `include/worker.h` + margin | 5500 ms |

`MARGIN` is 500 ms, for scheduling and for `docker exec`. The numbers of NFR-5:
`INTERVAL=2000 TIMEOUT=1000 FALL=3 CONNECT=1000 run.sh fault_refused fault_stopped`.

Times are read from the timestamps of the LB log, not from the polling loop.

## Test plan

Unless noted: rr, 2 workers, 3 UP backends. "Loop" = client1 sends requests one after another
during the whole test.

| Test | ID | Setup, action | Assertion |
|---|---|---|---|
| rr | FR-3 | 30 requests | 30 answers, each backend 10 +-2: every worker has its own cursor, so +-1 per worker |
| leastconn | FR-3 | web2 answers after 500 ms; 60 requests, 20 at a time | web2 gets at most 10 (rr would give it 20) |
| iphash | FR-3 | 10 requests from each of 3 clients | one backend per client; two clients may share one |
| fault_refused | FR-4 FR-5 NFR-5 | loop; kill the backend process of web2, then start it again | DOWN and UP within the bounds, `fails` of web2 grew, no attempt on it once DOWN, 0 failed requests |
| fault_stopped | FR-4 FR-5 NFR-5 | loop; `docker stop` web2, then start it again | DOWN within the bound, 0 failed requests, slowest request within one connect timeout |
| fault_paused | FR-5 | `docker pause` web2, 6 requests | web2 **stays UP**: the kernel still completes the handshake. The idle timeout closes the hung clients and `fails` of web2 grew |
| all_down | FR-5 | kill all 3 backends, 5 requests, start them again | client closed after at most 3 connect attempts, LB still works |
| admin | FR-6 | disable web1; kill it while disabled; enable; start it | stats add up to 30, 0 requests on disabled web1, enable shows DOWN and not UP, exit code 1 for an unknown name |
| drain | FR-6 | request of 2.5 s open on web1, `drain web1` | it completes, 10 new ones go elsewhere, active goes 1 -> 0 |
| reload | FR-7 | add web4 + SIGHUP, remove web1 + `lbctl reload` | web4 gets traffic, web1 none, same master and worker pids |
| reload_bad | FR-7 FR-10 | unknown directive in the config, SIGHUP and `lbctl reload` | ERROR with `file:line`, generation unchanged, traffic goes on |
| respawn | FR-8 NFR-6 | loop; `kill -9` worker 0 | new pid within 2 s, at most 1 failed request, 0 after the respawn |
| worker_term | FR-9 | 4 workers, 60 clients in parallel; `kill -TERM` each worker in turn | every worker drains and comes back; at most 1% of the requests fail, only by a reset (curl codes 7, 55, 56), never closed without an answer |
| crash_open | FR-8 NFR-2 | request open; `kill -9` its worker | the client sees the close. `todo`: `active_conns` of the backend goes back to 0 |
| robust_mutex | NFR-2 | `stub_worker --lock-and-die`, `lbctl reload` | reload works, one EOWNERDEAD warning, table intact |
| stop_graceful | FR-9 | request of 2 s open, SIGTERM | it completes, new ones are refused, exit code 0, shm region removed |
| stop_deadline | FR-9 | request of 20 s open, SIGTERM | cut at the drain deadline, exit code 0 |
| load | NFR-2 NFR-7 | 600 requests from 3 clients, 5 reloads, 10 `lbctl` | 600 answers and `total` = 600, same number of open fds in master and workers |

At the end of every test except the two stop tests: `active` back to 0 on every backend, no worker
restarted by surprise, LB exits with 0. After `respawn` and `crash_open` one leftover active
connection is accepted, see the `todo` above.

`checks.sh` runs master and real workers in a Debian container, on localhost. For the whole
`DURATION`: wrk with 16 connections, admin commands, good and broken reloads, a backend killed and
restarted. Then SIGTERM with one request open.

| Job | ID | Assertion |
|---|---|---|
| memcheck | NFR-7 | 0 errors, 0 bytes definitely lost, only fds 0-2 open at exit, for master and workers |
| asan | NFR-7 | no ASan, UBSan or LeakSanitizer report |
| tsan | NFR-2 | no TSan report. It sees the threads of the master; races between processes are covered by `total` and `active` |
| all three | NFR-7 | number of open fds before the load = after it |
