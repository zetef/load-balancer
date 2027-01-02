# Docker lab (D10)

Needs Docker with compose, nothing else. Port 8080 of the host must be free.

```bash
cd lab
docker compose up -d --build                      # everything, 1 loadgen
docker compose exec client1 curl -s 172.28.0.10:8080/      # backend N
docker compose exec lb lbctl show backends
docker compose up -d --scale loadgen=3            # more load generators
docker compose down

./run.sh                    # experiments 1-2: rr with a stopped backend, leastconn
experiments/iphash.sh       # experiment 3
experiments/faults.sh       # experiment 4: web2 killed, stopped, paused
experiments/limits.sh       # OS limits: open files, backlog, TIME_WAIT
experiments/capacity.sh workers    # experiment 5: 1, 2, 4 workers, 7 min on a quiet laptop
experiments/capacity.sh sources    # experiment 5: 1, 2, 4 loadgens, 5 min
experiments/capacity.sh clients    # experiment 5: 1000 connections and a slow client, 2 min
experiments/capacity.sh latency    # experiment 5: through the LB against direct, 6 min
experiments/capacity.sh bulk       # experiment 5: a 100 MiB download, LB against direct, 10 s
```

The scripts start the lab themselves and take it down at the end. The pass/fail tests are in
[tests/integration](../tests/integration/README.md), on their own network.

## Topology
One bridge, `172.28.0.0/24`. `lb.conf` takes only `ip:port`, so everything it names has a fixed address.

| Service | Address | What runs |
|---|---|---|
| lb | .10, port 8080 also on the host | master (health checks, `lbctl`) and 2 workers |
| web1, web2, web3 | .11, .12, .13 | `backend <id> 9000`, answers with its id |
| client1, client2, client3 | .21, .22, .23 | nothing, for `curl` |
| loadgen | from .128 up | nothing, for `wrk` and `ab` |

- Master and workers are in one container because they share `/dev/shm`, and every container has its own.
- The backend is not the main process of web1-3. After `pkill backend` the container and its address stay, so a connect gets ECONNREFUSED. `docker compose stop web2` takes the address away too.
- `init: true` puts a small init at PID 1: it passes SIGTERM on, so stop does not wait 10 s, and it reaps the backend when it dies.

## Command -> compose key

| Command and flag | Compose key |
|---|---|
| `docker network create lab` | top-level `networks: lab:` |
| `--subnet 172.28.0.0/24` | `networks.lab.ipam.config[].subnet` |
| `--gateway 172.28.0.1` | `networks.lab.ipam.config[].gateway` |
| `--ip-range 172.28.0.128/25` | `networks.lab.ipam.config[].ip_range`, so a loadgen never takes .11 |
| `docker run --network lab` | `services.<s>.networks` |
| `--ip 172.28.0.11` | `services.<s>.networks.lab.ipv4_address` |
| `docker build -f lab/Dockerfile .` | `build.context`, `build.dockerfile` |
| `-t lb-lab`, the image name | `image` |
| the command after the image name | `command` |
| `--init` | `init` |
| `-e ID=1` | `environment` |
| `-p 8080:8080` | `ports` |
| `-v ./lab:/etc/lb:ro` | `volumes` |
| `--ulimit nofile=65536` | `ulimits.nofile` |
| `--cpus 1` | `cpus` |
| `--cpuset-cpus 0-3` | `cpuset` |
| `--sysctl net.core.somaxconn=4096` | `sysctls` |
| `docker run` N times | `docker compose up --scale loadgen=N` |

## Image
Two stages: the first has gcc and make (409 MB), the second only the binaries, glibc and a few tools (144 MB).

It is Debian and not Alpine. A binary built with glibc does not start on Alpine, which has musl. From the root of the repo, after `make`: `docker run --rm -v "$PWD:/x" alpine:3.22 /x/lb` says `exec /x/lb: no such file or directory`. The file is there, the missing one is its interpreter, `/lib64/ld-linux-x86-64.so.2` (see `file lb`). The code has to be compiled on Alpine, and today that stops at `strerror_r` in `src/master/health.c`: glibc returns a `char *`, musl an `int`.

## Settings
From the environment of `docker compose up`:

| Variable | Default | What it sets |
|---|---|---|
| `WEB1_DELAY`, `WEB2_DELAY`, `WEB3_DELAY` | 0 | ms the backend waits before it answers |
| `LB_CPUS` | 0 | CPU limit of the LB container, 0 = none |
| `LB_CPUSET`, `WEB_CPUSET`, `LOAD_CPUSET` | all | cores for the LB, the backends, loadgen |
| `LB_NOFILE` | 65536 | open files per process |
| `LB_SOMAXCONN` | 4096 | limit for the listen backlog, the worker asks for 4096 |
| `LAB_CONF` | `./` | directory with `lb.conf`; start it with `./` or `../` |

## Results, 2026-12-31
2 workers, 3 backends, LB code of 1f9dbc1.

### 1. Round robin, `run.sh`
30 requests one after another from client1.

| | web1 | web2 | web3 |
|---|---|---|---|
| all UP | 10 | 10 | 10 |
| web2 stopped | 15 | 0 | 15 |
| web2 started again | 10 | 10 | 10 |

Every worker has its own cursor, so 11/10/9 is possible too. While web2 was stopped all 30 requests got an answer.

### 2. Least connections, `run.sh`
web2 answers after 2 s, 30 requests started 50 ms apart.

| | web1 | web2 | web3 |
|---|---|---|---|
| leastconn | 15 | 1 | 14 |

The request on web2 stays open, so web2 has more connections than the others and is not picked. Round robin would give it 10. All 30 at the same moment would not show this: every backend would have the same count.

### 3. IP hash, `experiments/iphash.sh`
10 requests from each client.

| Client | Address | Answers |
|---|---|---|
| client1 | 172.28.0.21 | 10 x backend 2 |
| client2 | 172.28.0.22 | 10 x backend 3 |
| client3 | 172.28.0.23 | 10 x backend 1 |
| loadgen-1 | 172.28.0.128 | 10 x backend 1 |
| loadgen-2 | 172.28.0.129 | 10 x backend 2 |
| loadgen-3 | 172.28.0.130 | 10 x backend 3 |
| loadgen-4 | 172.28.0.131 | 10 x backend 1 |
| loadgen-5 | 172.28.0.132 | 10 x backend 2 |

The worker hashes the client address from accept4, without the port, and takes `hash % number of UP backends`. Both workers read the same backend table, so they get the same result, with no shared cursor. When a backend goes DOWN the number changes and clients can move, also those of the healthy backends.

### 4. Three faults, `experiments/faults.sh`
client1 starts a request every 100 ms and does not wait for the previous one. web2 is lost for 5 s, then comes back. Counted from the fault until 1 s after web2 is UP again. Health check every 1000 ms with 300 ms timeout, 2 failures for DOWN; connect timeout 500 ms, idle timeout 2000 ms.

| web2 is | Requests | Failed | Slowest answer ms | DOWN after ms | UP after ms | passive_failures |
|---|---|---|---|---|---|---|
| killed | 82 | 0 | 7 | 1258 | 2171 | 5 |
| stopped | 85 | 0 | 507 | 1567 | 2074 | 6 |
| paused | 62 | 11 | 1504 | - | - | 11 |

UP is counted from the command that brings web2 back, so the start of the container is in it.

| web2 is | Packets between the LB and web2 | Worker log | What the worker does |
|---|---|---|---|
| killed (`pkill`) | SYN, RST after 31 us: the kernel of web2 is there, nobody listens on the port | `connect web2: Connection refused` | tries another backend at once |
| stopped | SYN, then nothing: the address is gone | `connect web2: Connection timed out` | tries another backend after 500 ms |
| paused | SYN, SYN-ACK, request, ACK, then nothing: the process is frozen, its kernel is not | `idle timeout: web2 did not answer in 2000 ms` | closes the client, no retry |

- After DOWN web2 gets no more connections, so only the requests before it pay for the fault: 5 refused, 6 with 500 ms extra.
- Stopped gives a timeout and not EHOSTUNREACH. The LB still has the MAC address of web2 in its ARP cache, so the SYN leaves and nobody answers. Without that entry ARP needs about 3 s to give up, and our 500 ms pass first. In one of 3 runs the first connect was still refused: the process dies a moment before the address goes away.
- Paused stays UP: the health check only connects, and the kernel of web2 accepts that. The clients sent there fail for as long as the pause lasts. The worker does not retry because web2 already has the request and could run it twice. The slowest answer is a request that got to web2 near the end and was answered after the unpause.
- web1 saw 151 new connections, all from 172.28.0.10. The LB opens its own connection, so a backend never sees the address of a client.

The same faults as pass/fail tests: `fault_refused`, `fault_stopped`, `fault_paused` in `tests/integration`, 3 runs each on the same code, all ok, 0 failed requests in the first two.

### 5. OS limits, `experiments/limits.sh`
2027-01-02, LB code of 4bbe3d4, 1 worker. Two runs gave the same picture, the numbers are from the second.

#### Open files
The LB starts with `LB_NOFILE=256`. All clients connect at once and every backend needs 150 ms per answer. In rows 2 and 3 `prlimit` lowers the limit of the running worker, then puts it back after 4 s.

| Limit | Clients | Files open after 1 s | Waiting in the backlog | Answered | Slowest s | Worker log |
|---|---|---|---|---|---|---|
| 256, from the start | 300 | 247 | 162 | 300 | 14.9 | 9 x `the fd limit: accept paused` |
| 27, on the running worker | 100 | 21 | 75 | 100 | 5.1 | 41 x `accept4: Too many open files` |
| 28, on the running worker | 100 | 7 | 0 | 10 | 0.6 | 90 x `connect webN: Too many open files` |

- A connection needs 2 files, one for the client and one for the backend. The idle worker has 7 open. At start it reads its limit and takes at most (256 - 16) / 2 = 120 connections, so 7 + 240 = 247 files. It never gets EMFILE: at 120 it stops accepting and the other clients wait in the kernel.
- With 27 there is room for 10 connections and nothing is left, so `accept4` fails. The listener stays readable and epoll would report it forever. The worker does not accept for 100 ms (21 files and not 27: some connections just ended in such a pause), hence about 10 log lines per second and 0% CPU in the 3 s measured. Nobody is lost.
- With 28 one file is left. `accept4` takes it and the socket for the backend fails, so the client is closed without an answer, then the next one. 90 of 100 are lost in under a second. The 16 files kept at start are there so that this does not happen.
- EMFILE is our problem, not the backend's: `passive_failures` stays the same. The same worker answers again after the limit goes back up.

#### Listen backlog
`LB_SOMAXCONN=16`, the worker is stopped with `kill -STOP` for about 3 s, 100 clients connect at once.

| `ss -ltn` Recv-Q | Send-Q | `TcpExtListenOverflows` | Answered | Slowest s |
|---|---|---|---|---|
| 17 | 16 | +249 | 100 | 5.8 |

- The worker asks for 4096, the kernel takes the smaller of 4096 and `somaxconn`. Send-Q is the limit, Recv-Q the connections nobody accepted yet. The kernel refuses when there are more than 16, so 17 get in. In 1 of 8 more bursts it was 18: the check and the add are not one atomic step, and two handshakes can end at the same time.
- Nobody gets an error. The SYN of the other 83 is dropped and the client sends it again every second (`tcp_syn_linear_timeouts` = 4, older kernels wait 1, 3, 7 s). 249 is 83 x 3, the tries until the counter was read; the other run had 332, 83 x 4. They connect after 4 s, or 5 s if all of them trying at once filled the 17 places again. So a full backlog looks like a slow LB, not like a broken one.

#### TIME_WAIT
`wrk` with 50 connections for 5 s, 173372 requests, each with a new connection on both sides of the LB. Counted right after.

| Where | Connection | TIME_WAIT |
|---|---|---|
| loadgen | wrk -> LB | 30756 |
| lb | wrk -> LB | 1386 |
| lb | LB -> backends | 20 |
| web1, web2, web3 | LB -> backends | 13967, 13967, 13972 |

- TIME_WAIT stays on the side that closes first. The backend closes after its answer, and wrk usually closes before our FIN gets to it. The LB is almost never first here. With a single connection it is, probably because the worker has nothing else to do and its FIN gets to wrk first (5 s with `-c1`: 31696 entries on the LB for wrk -> LB, 62 for LB -> backends). That does not cost the LB any port, there it is the side that accepts. The health checks are always first: the master connects and closes, 3 times per second.
- The numbers stop at half of the port range, because `connect` takes the even ports first: all ports in the two lists are even. The LB has 28232 ports, so 14116 even ones for each backend, and wrk has 31988. After that the ports are used again, in two different ways:
  - LB -> backends: the TIME_WAIT is on the backend, so the port is free on the LB. The kernel of the backend accepts the new SYN over the old entry.
  - wrk -> LB: the TIME_WAIT is on loadgen, the side that connects. It can take the port again after 1 s only because `compose.yaml` sets `tcp_tw_reuse` to 1.
- If the LB closed first it would run out of ports, see Profile in [bench/README.md](../bench/README.md).

### 6. Capacity, `experiments/capacity.sh`
2027-01-02. LB code of 135d7df for the first two parts, 55b3bd9 for the others. In the first three parts every row is the run with the middle req/s of 3, 30 s each, one after another on a quiet laptop, with an LB restart before each run (`sources`: before each round of 1, 2, 4). The LB has 4 CPUs (cores 0-3), the backends cores 4-5, loadgen cores 6-9. 100% is one CPU. A request is a new connection on both sides. TIME_WAIT (`ss -s` right after the load, on the first loadgen) comes from one more run of 30 s per row, which gave the same picture: 1.79x and 2.91x for the workers, 1.23x for 4 loadgens.

No errors, full backlogs or failed connects in any of the 28 runs of the first two parts, and no WARN or ERROR in the LB log.

#### More workers
200 connections, 12 backends (4 processes in each web container).

| Workers | Loadgens x connections | Req/s | min - max | Against 1 worker | p50 ms | p99 ms | LB CPU % | Backends CPU % | loadgen CPU % | TIME_WAIT lb | TIME_WAIT loadgen |
|---|---|---|---|---|---|---|---|---|---|---|---|
| 1 | 1 x 200 | 23351 | 23235 - 23580 | 1.00x | 8.26 | 9.92 | 105 | 48 | 84 | 431 | 31794 |
| 2 | 1 x 200 | 43276 | 42660 - 43345 | 1.85x | 3.90 | 6.81 | 193 | 92 | 301 | 1769 | 31412 |
| 4 | 1 x 200 | 72119 | 71751 - 72194 | 3.09x | 2.02 | 5.59 | 317 | 143 | 350 | 5381 | 30111 |
| 4 | 2 x 100 | 75781 | 75453 - 75868 | 3.25x | 2.32 | 5.74 | 343 | 150 | 475 | 7077 | 31362 |

NFR-3 asks for 1.6x with 2 workers and 2.5x with 4: met.

- One and two workers fill their cores. Four use 3.2 of 4, so the LB is not the only limit there. A second loadgen gives 5% more, so part of it was wrk.
- p50 is mostly waiting in line: 200 connections / 23351 per second = 8.6 ms. More workers empty the line faster.
- The number of backends matters. A test backend serves one client at a time and its backlog holds 65 others, so 3 backends have room for about 200 connections. In an earlier 5 s trial with 4 workers, 3 backends gave a p99 of 455 ms and 12 gave 6 ms, at the same 66000 req/s. The full backlog is the likely cause, that trial did not count overflows.
- loadgen has nearly all of its 31988 ports in TIME_WAIT after every run. The load goes on because a port can be used again after 1 s (`tcp_tw_reuse`, section 5).

#### More client machines
2 workers, 6 backends, 50 connections from each loadgen.

| Loadgens | Req/s, all together | min - max | Against 1 loadgen | p50 ms | worst p99 ms | LB CPU % | loadgen CPU % | TIME_WAIT lb | TIME_WAIT loadgen |
|---|---|---|---|---|---|---|---|---|---|
| 1 | 35878 | 35192 - 36485 | 1.00x | 1.38 | 2.16 | 153 | 134 | 2110 | 30639 |
| 2 | 46121 | 45748 - 46345 | 1.29x | 2.07 | 3.42 | 198 | 178 | 2185 | 31548 |
| 4 | 44248 | 43694 - 44381 | 1.23x | 4.42 | 6.63 | 199 | 208 | 2411 | 31607 |

NFR-4 asks that the total does not drop from 1 to 4 loadgens: met.

- One loadgen does not fill the 2 workers, two do. From there more clients only wait longer: p50 doubles and the total loses 4%.
- The next limit is conntrack, the table in which the firewall keeps every connection, closed ones too for a while. It has room for 262144. The LB container had 212653 = 4 loadgens x 31988 ports + 6 backends x 14116 ports, plus a few. 12 backends and 4 loadgens would need about 297000, so new connections could be dropped (calculated, not tested). That is why this test has 6.

#### 1000 connections and a slow client
LB code of 55b3bd9, 3 runs of 30 s. 1 worker, `LB_NOFILE=4096`, `wrk -t4 -c1000`. Next to it, one client sends a byte per second of its request for the whole run, and a new `curl` starts every 100 ms. 18 backends, 2 of them drained: a test backend serves one client at a time, so the one that has the slow client takes no others, and 17 would not fit in conntrack.

| Connections | Req/s | min - max | p50 ms | p99 ms | LB CPU % | Errors | Overflows | Failed connects | Conntrack |
|---|---|---|---|---|---|---|---|---|---|
| 1000 | 19583 | 19147 - 20317 | 49.89 | 59.63 | 113 | 0 | 0 | 0 | 249351 |

| Run | curls | Failed | p50 ms | Slowest ms | Over 100 ms | Slow client: bytes, answer |
|---|---|---|---|---|---|---|
| 1 | 299 | 0 | 40.5 | 61.3 | 0 | 35, `backend 1` |
| 2 | 299 | 0 | 43.2 | 66.9 | 0 | 35, `backend 1` |
| 3 | 298 | 0 | 40.1 | 57.0 | 0 | 34, `backend 1` |

NFR-1 asks for 0 errors with 1000 connections on 1 worker, and a `curl` under 100 ms next to a slow client: met.

- The slow client costs the worker one wakeup per second. It stays connected for the whole run and gets its answer when its request ends.
- The 40 ms of a `curl` are waiting in line, not the slow client: 1000 connections / 19583 per second = 51 ms for wrk.
- The backlog had to grow from 511 to 4096 for this. In short trials with 511 only about 510 connections were served at a time. The SYN of the others was dropped and sent again after 1 s, and one `curl` took 1052 ms. wrk does not show it: its latency does not count the wait for connect.
- Conntrack is the next limit, 249351 of 262144.

#### Latency against direct
`wrk` through the LB (1 worker, 3 backends) and straight to web1, in turns, 3 rounds with an LB restart before each. 30 s with 100 connections, 10 s with 50 and 1. Each column is the median of its 3 values, as NFR-8 asks.

| Connections | Path | Req/s | p50 ms | p99 ms | p50 added | p99 added |
|---|---|---|---|---|---|---|
| 100 | direct | 80997 | 0.37 | 0.88 | | |
| 100 | LB | 26205 | 3.30 | 4.87 | 2.93 | 3.99 |
| 50 | direct | 81130 | 0.25 | 0.63 | | |
| 50 | LB | 26589 | 1.62 | 2.51 | 1.37 | 1.88 |
| 1 | direct | 31301 | 0.01 | 0.01 | | |
| 1 | LB | 15937 | 0.03 | 0.08 | 0.02 | 0.07 |

NFR-8 asks for at most 0.5 ms more at p50 and 2 ms at p99, with 100 connections: NOT met. No errors in any run.

- The added time is the line in front of the worker, which is at 100% CPU. It needs 1 / 26205 s = 38 us for a connection, so the last of 100 waits 3.8 ms. With 50 connections the p50 is half, with one it is 0.03 ms.
- wrk always sends as fast as it can, so 100 connections mean 100 in line. Direct, its 2 threads are probably the limit (loadgen CPU 204%). The latency with more workers was not measured.
- Direct, 100 connections are more than the 65 that fit in the backlog of web1: 3503 overflows in the 3 runs. With 50 there are none and the p50 target is still not met, so this does not change the result.

#### A big download
`curl` of 100 MiB from `bench/source.py` in its own container, direct and through the LB (1 worker), in turns, 5 runs each. The second pair is the same with 1 GiB, because 100 MiB take only 15 to 30 ms. A browser tab used about a quarter of a CPU during these runs.

| Size | Path | MB/s | min - max | Against direct |
|---|---|---|---|---|
| 100 MiB | direct | 6568 | 6454 - 6806 | |
| 100 MiB | LB | 3409 | 3216 - 3497 | 52% |
| 1 GiB | direct | 7420 | 7383 - 7685 | |
| 1 GiB | LB | 3671 | 3635 - 3740 | 49% |

NFR-9 asks for 70% with 100 MB: NOT met. It is close to the 45% on loopback, see [bench/README.md](../bench/README.md).

- Direct, each byte is copied twice, into the kernel and out of it. Through the LB it is four times, because the worker reads it into its buffer and writes it again.
- `splice` would skip the two copies in the worker. Not written, so not measured.
