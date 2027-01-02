# Benchmarks (D8)

    bench/run.sh "label"        one table row, options in the header of the script
    bench/syscalls.sh           syscalls per request, run it right after the row it describes
    bench/bulk.sh "label"       MB/s for a 1 GiB download, direct and through the LB, same build as the last row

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
`bench/syscalls.sh`, 10000 requests from ab, 10 connections. The baseline has 21.7 per request, now 18.7.

| Syscall | Baseline | Now | Why |
|---|---|---|---|
| epoll_ctl | 7 | 5 | ADD client, ADD backend; MOD both to EPOLLIN after the connect; MOD backend to 0 after its FIN; baseline: DEL both before close |
| recvfrom | 4 | 4 | request, answer, FIN of the backend, FIN of the client |
| sendto | 2 | 2 | request, answer |
| shutdown | 2 | 1 | the first FIN is passed on to the other side; baseline: the second one too |
| close | 2 | 2 | client, backend |
| accept4 | 1.1 | 1.1 | the client, plus the EAGAIN that ends the loop |
| socket, connect | 1 + 1 | 1 + 1 | connection to the backend |
| getsockopt | 1 | 1 | SO_ERROR, the result of the non-blocking connect |
| epoll_wait | 0.5 | 0.5 | one call returns the events of several connections |

Removed:
- The two DEL (21.7 -> 19.7): close takes the fd out of epoll by itself when no other fd points to the same socket. The worker never forks and never duplicates a connection. The DEL in `update_interest` stays, there the fd is still open and EPOLLHUP would be reported forever.
- The last shutdown (19.7 -> 18.7): when the other direction is already done the pair closes right after, and close sends the FIN after the bytes still queued. It would send RST only with unread data, and here everything was read up to the FIN.

## Profile
One worker at 50 connections, 18970 req/s, `perf stat -p <worker>` for 4 s, `perf record` for 3 s and `ss` after the run. Measured on 0474d1c, after the optimizations below.

| What | Value | Why |
|---|---|---|
| CPU used | 70% of a core | the rest is waiting in epoll_wait |
| Kernel / our code | 98.4% / 1.6% of the cycles | our code makes the calls and picks the backend, the TCP work is in the kernel |
| Cycles per request | 193000 kernel, 3100 ours | two TCP connections opened and closed |
| Context switches | 1845 per second, 0.1 per request | 90% voluntary: epoll_wait has nothing to give |
| Page faults | 0.14 per request | the heap grows and shrinks (brk) |
| TIME_WAIT after the run | 56800 | see below |

- About 26% of the worker's CPU is the firewall of the laptop: nf_tables 19%, nf_conntrack 5%, nf_nat 2%. firewalld and Docker put rules there, and every packet on loopback goes through them. It slows the direct runs too. In the lab the traffic goes through a Docker network, so measure it again there.
- TIME_WAIT stays for 60 s on the side that closes first. The backend closes after every answer, so 42000 are on the backends. The other 14700 are between wrk and the LB, almost all on wrk: it has the whole body and closes before our FIN.
- About 14100 per destination (18080, 19001, 19002, 19003) is half of the 28232 ephemeral ports: connect tries the ports of one parity first.
- TIME_WAIT blocks a port only on the side that called connect. Towards the backends it is on the backend, so the LB can use its port again at once. Towards the LB it is on wrk, which reuses its ports (`tcp_tw_reuse` = 2, loopback only): `TcpExtTWRecycled` went up by 113000 for the 168000 connections of one run. If the LB closed first, without reuse, it could open only 28232 / 60 s = 470 new connections per second to each backend.

## Optimizations
Old and new are started in turns (A B B A ...), one LB start per run, 1 worker, 50 connections, 3 backends. Compare only inside this table, the baseline is from another hour.

### Three syscalls less per request
10 starts each, 8 s per start. Instructions and cycles: `perf stat` on the worker for 4 s, divided by the connections it counted in that time, 3 starts each.

| | Old (d628fdc) | New (8097ac5) |
|---|---|---|
| Syscalls per request | 21.7 | 18.7 |
| Req/s, median (min - max) | 18273 (17857 - 19235) | 18414 (18083 - 18649) |
| Kernel instructions per request | 237920 - 238473 | 236472 - 236911 |
| Kernel cycles per request | 194745 - 196393 | 194774 - 197365 |

No measurable difference in req/s or cycles. Only 0.6% fewer kernel instructions: close still has to do the work of the DEL and of the FIN, we save just the entry into the kernel. A request opens and closes two TCP connections, and that is where the 237000 instructions go. Kept, because the code is shorter and the behavior is the same.

### Relay buffer: 4, 16 or 64 KiB, and no zeroing
One buffer per direction. Per start: 6 s of short requests, then 9 downloads of 1 GiB. Starts in turns, 2 for 4 KiB and for 64 KiB with calloc, 4 for the others. Each cell is the range over the starts, MB/s is the median of the 9 downloads. Direct: 6700 - 9000 MB/s. A compiler was running next to some of the starts.

| Buffer | Allocated with | Req/s | p50 ms | p99 ms | Our cycles per request | Kernel cycles per request | LB MB/s |
|---|---|---|---|---|---|---|---|
| 4 KiB | calloc | 17710 - 18087 | 1.91 - 2.11 | 8 - 16 | 5500 - 6500 | 207000 - 225000 | 1667 - 1942 |
| 16 KiB (old) | calloc | 17586 - 17889 | 1.85 - 2.07 | 12 - 16 | 6600 - 8400 | 197000 - 221000 | 2751 - 2924 |
| 64 KiB | calloc | 16899 - 17015 | 2.21 - 2.25 | 11 - 12 | 20300 - 20700 | 225000 - 232000 | 3419 - 3492 |
| 16 KiB | malloc | 17397 - 18420 | 1.81 - 1.95 | 13 - 16 | 4600 - 4700 | 195000 - 208000 | 2691 - 2894 |
| 64 KiB (new) | malloc | 17447 - 17892 | 1.99 - 2.07 | 14 - 16 | 4800 - 5400 | 210000 - 231000 | 3229 - 3387 |

- No zeroing, kept: calloc clears both buffers for a request of a few hundred bytes. At 64 KiB that costs 5% of the req/s and 14 MiB of memory at the peak of the short requests, 3 MiB without. `len` and `off` start at 0 and only bytes written by recv are ever sent, so the old content of the buffer never gets out.
- 64 KiB, kept: a bigger buffer means fewer recv, send and epoll_wait calls per MiB. Downloads are 19% faster than with 16 KiB, with 4 KiB they are 37% slower.
- What 64 KiB costs: p50 about 0.1 ms higher and 10% more kernel cycles per request, in all 4 starts. Same number of instructions, so probably cache misses, not checked. No measurable difference in req/s. Memory when 10k clients read slowly: 0.6 GiB instead of 160 MiB, double if both directions are stuck.
- Syscalls per request do not change: 18.7 with 16 KiB, 18.8 with 64 KiB (brk).
- NFR-9 (70% of the direct MB/s) is not met on loopback: about 45%, 38% before. Direct copies each byte twice, through the LB it is four times.

### -O2
2 starts each, in turns, 64 KiB buffers. Same protocol as above.

| | -O0 | -O2 |
|---|---|---|
| Req/s | 17623 - 18288 | 17664 - 17832 |
| p50 ms | 1.80 - 1.96 | 1.95 - 1.97 |
| p99 ms | 12 - 15 | 15 |
| Our instructions per request | 5695 - 5705 | 2926 - 2939 |
| Our cycles per request | 4600 - 4700 | 3450 - 3480 |
| Kernel cycles per request | 194000 - 213000 | 212000 - 213000 |
| LB MB/s | 3390 - 3590 | 3400 - 3445 |

Half the instructions in our code, but our code is 2% of the cycles, so req/s and MB/s do not move. The compiler flags of the worker do not change the kernel. Syscalls stay the same. Kept: it costs nothing and it is how a release is built. `OPT=-O0` turns it off.
