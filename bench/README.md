# Benchmarks (D8)

    bench/run.sh "label"        one table row, options in the header of the script
    bench/syscalls.sh           syscalls per request, run it right after the row it describes

## Method
- One change per row. The LB is rebuilt with the flags of that row, the backends always with the same ones.
- 5 s warm-up, then 3 runs of 30 s. The row is the median run, spread is (max - min) / max. Over 10% the script warns and the row is not used.
- Cores: LB on 0-3 (P-cores), backends on 4-6, wrk on 7-9 (E-cores). Governor `performance`, laptop plugged in.
- Rows are measured one after another, never two at once and never next to the tests.
- LB CPU: user and system time of the workers, plus softirq of the LB cores. On loopback the kernel does the TCP work in softirq and does not charge it to the process. 100% is one core.
- wrk is a closed loop: it sends the next request only after the previous answer. When the LB is slow wrk slows down too, so the real p99 is worse than the one here.
- The backend closes after every answer, so a request is a new connection on both sides. The rows show connections per second, not MB/s.

## Baseline, 2026-12-31
As the Makefile builds it: no -O2, 16 KiB buffers. 50 connections, 3 backends, round robin. No errors in any row.

| Variant | Workers | Conns | Runs | Req/s | p50 ms | p99 ms | LB CPU % (user+sys+softirq) | Spread % |
|---|---|---|---|---|---|---|---|---|
| direct | - | 50 | 3 x 30 s | 102780 | 0.28 | 0.90 | - | 4 |
| LB | 1 | 50 | 3 x 30 s | 21839 | 1.72 | 5.68 | 2+46+43 | 5 |
| LB, started again | 1 | 50 | 3 x 10 s | 18805 | 2.00 | 11.22 | 2+46+41 | 1 |
| LB | 2 | 50 | 3 x 10 s | 28301 | 1.11 | 5.36 | 3+69+58 | 4 |
| LB | 4 | 50 | 3 x 10 s | 60847 | 0.45 | 2.58 | 7+144+116 | 9 |
| direct | - | 3 | 3 x 10 s | 14624 | 0.01 | 0.07 | - | 0 |
| LB | 1 | 3 | 3 x 10 s | 15157 | 0.10 | 0.27 | 1+33+35 | 2 |

- Added latency: read it from the rows with 3 connections, about 0.1 ms at p50 and 0.2 ms at p99. With 50 connections p50 is mostly waiting in line.
- The runs of one start agree, but two starts of the same LB differ by 14% (21839 and 18805). To compare two variants, alternate them (A B A B) and look at the CPU and the syscalls too.
- Our own code is 2% of a core, the rest is the kernel.
- One worker is idle about 17% of the time at 50 connections. In those gaps wrk is running (2.7 of its 3 threads), so the two work in turns. Not the cause: retransmissions, the accept queue, the number of backends (1 to 16), sleeping cores, wrk on faster cores. Still open.

## Syscalls per request
`bench/syscalls.sh`, 10000 requests from ab, 10 connections, 3 runs with the same result: 21.7 per request.

| Syscall | Per request | Why |
|---|---|---|
| epoll_ctl | 7 | ADD client, ADD backend; MOD both to EPOLLIN after the connect; MOD backend to 0 after its FIN; DEL both before close |
| recvfrom | 4 | request, answer, FIN of the backend, FIN of the client |
| sendto | 2 | request, answer |
| shutdown | 2 | each FIN is passed on to the other side |
| close | 2 | client, backend |
| accept4 | 1.1 | the client, plus the EAGAIN that ends the loop |
| socket, connect | 1 + 1 | connection to the backend |
| getsockopt | 1 | SO_ERROR, the result of the non-blocking connect |
| epoll_wait | 0.5 | one call returns the events of several connections |

Avoidable: the two DEL, because close takes the fd out of epoll by itself, and the shutdown of the backend, which is closed right after it.
