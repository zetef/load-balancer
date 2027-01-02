# Integration test results

2026-12-27, code of PR #16 (C7). Laptop with 16 CPUs, Docker 29.10. Generated with `report.sh`;
a range is the smallest and the largest value over all runs. The tests are described in
[README.md](README.md).

`todo` rows are open work, not passes: the relay idle timeout is D6 (closed since, see "D6 and D7"
below), and `active_conns` after a killed worker needs a decision on the shm contract.

## Full suite, 10 runs

`run.sh -n 2` on 5 labs at the same time, 4 of them with the tests in random order. No `not ok` line.

| Test | ID | Expected | Result | Measured |
|---|---|---|---|---|
| rr | FR-3 | 30 requests, 10 per backend, +-1 per worker | ok 10/10 | web1 10-11, web2 10, web3 9-10 |
| leastconn | FR-3 | 60 requests, 20 at a time: slow web2 gets at most half of its rr share (20) | ok 10/10 | web1 25-30, web2 2-3, web3 27-33 |
| iphash | FR-3 | each of 3 clients always gets the same backend | ok 10/10 |  |
| fault_refused | FR-4 FR-5 NFR-5 | process killed: DOWN in fall x interval, 0 failed requests, UP after restart | ok 10/10 | down_ms 818-855, passive_failures 9-10, up_ms 788-1033, requests 63-66, failed 0 |
| fault_stopped | FR-4 FR-5 NFR-5 | container stopped: DOWN in fall x interval + timeout, 0 failed requests, at most one connect timeout of delay | ok 10/10 | down_ms 991-1030, requests 22-37, failed 0, max_ms 513-520 |
| fault_paused | FR-5 | container paused: health check keeps it UP; idle timeout closes the client (needs D6) | todo: idle timeout not in the worker yet (D6): 2 clients left hanging | hung 2, passive_failures 0 |
| all_down | FR-5 | 3 dead backends: client closed after at most 3 attempts, LB survives | ok 10/10 | max_ms 8-11 |
| admin | FR-6 | stats add up to 30; disabled web1 gets 0 of 30; enable shows the real health | ok 10/10 |  |
| drain | FR-6 | open request on drained web1 completes, no new ones, active falls to 0 | ok 10/10 |  |
| reload | FR-7 | SIGHUP adds web4, lbctl reload removes web1; same master and workers | ok 10/10 | web4 9-10 |
| reload_bad | FR-7 FR-10 | broken config: ERROR with file:line, generation unchanged, traffic goes on | ok 10/10 |  |
| respawn | FR-8 NFR-6 | kill -9 on a worker: new pid within 2 s, at most the open request fails | ok 10/10 | respawn_ms 156-162, requests 16-18, failed 0 |
| crash_open | FR-8 NFR-2 | kill -9 on a worker with an open request: active_conns back to 0 (contract decision) | todo: active_conns keeps the connections of a killed worker (decide with lb_shm.h) | active_left 1 |
| robust_mutex | NFR-2 | lock holder dies: next reload recovers (EOWNERDEAD), table intact | ok 10/10 |  |
| stop_graceful | FR-9 | SIGTERM: open request completes, new ones refused, exit code 0 | ok 10/10 | stop_ms 1880-1891 |
| stop_deadline | FR-9 | request longer than the drain: cut at the 5 s deadline, exit code 0 | ok 10/10 | stop_ms 5026-5034 |
| load | NFR-2 NFR-7 | 600 requests, 5 reloads, 10 lbctl: every request counted, same open fds as before | ok 10/10 |  |

## NFR-5 with its own numbers

`INTERVAL=2000 TIMEOUT=1000 FALL=3 CONNECT=1000 run.sh fault_refused fault_stopped`, 3 runs.
Required: DOWN within 6 s (process killed) and 7 s (container stopped), 0 failed requests, extra
delay of at most one connect timeout (1 s). `max_ms` is the whole request, curl included.

| Test | ID | Expected | Result | Measured |
|---|---|---|---|---|
| fault_refused | FR-4 FR-5 NFR-5 | process killed: DOWN in fall x interval, 0 failed requests, UP after restart | ok 3/3 | down_ms 5802-5805, passive_failures 72-74, up_ms 3452-3535, requests 257-262, failed 0 |
| fault_stopped | FR-4 FR-5 NFR-5 | container stopped: DOWN in fall x interval + timeout, 0 failed requests, at most one connect timeout of delay | ok 3/3 | down_ms 6276-6340, requests 106-109, failed 0, max_ms 1018-1058 |

## NFR-6, 20 respawns

`run.sh -n 20 respawn`. Required: at most 2 s, 0 failures after the respawn.

| Test | ID | Expected | Result | Measured |
|---|---|---|---|---|
| respawn | FR-8 NFR-6 | kill -9 on a worker: new pid within 2 s, at most the open request fails | ok 20/20 | respawn_ms 157-175, requests 15-17, failed 0 |

## D6 and D7, 2026-12-31

3 labs at the same time, 5 runs each. In `worker_term` the failed requests are connections reset
when the worker closes its listening socket (decision 20).

| Test | ID | Expected | Result | Measured |
|---|---|---|---|---|
| worker_term | FR-9 | SIGTERM on each of 4 workers under load: all of them drain, at most 1% of the requests cut | ok 15/15 | requests 3838-5155, failed 0-1 |
| disable | FR-6 | open request on disabled web1 is cut within a second, the others go on | ok 15/15 | cut_ms 304-429 |
| fault_paused | FR-5 | container paused: health check keeps it UP; idle timeout closes the client | ok 15/15 | hung 0, passive_failures 2 |

## Memory, fds and races

`checks.sh`, 60 s of load per job. The request counts are not a benchmark: the LB runs under
valgrind or a sanitizer.

| Test | ID | Expected | Result | Measured |
|---|---|---|---|---|
| memcheck | NFR-2 NFR-7 | 60 s of load, admin, reload, faults: 0 errors, 0 bytes definitely lost, only std fds open at exit | ok 1/1 | requests 379406, rounds 73 |
| asan | NFR-2 NFR-7 | 60 s of load, admin, reload, faults: no ASan, UBSan or LeakSanitizer report | ok 1/1 | requests 880224, rounds 65 |
| tsan | NFR-2 NFR-7 | 60 s of load, admin, reload, faults: no TSan report | ok 1/1 | requests 732754, rounds 66 |
