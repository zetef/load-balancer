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
| `LB_CPUSET` | all | cores the LB may use |
| `LB_NOFILE` | 65536 | open files per process |
| `LB_SOMAXCONN` | 4096 | limit for the listen backlog, the worker asks for 511 |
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

- The worker asks for 511, the kernel takes the smaller of 511 and `somaxconn`. Send-Q is the limit, Recv-Q the connections nobody accepted yet. The kernel refuses when there are more than 16, so 17 get in. In 1 of 8 more bursts it was 18: the check and the add are not one atomic step, and two handshakes can end at the same time.
- Nobody gets an error. The SYN of the other 83 is dropped and the client sends it again every second (`tcp_syn_linear_timeouts` = 4, older kernels wait 1, 3, 7 s). 249 is 83 x 3, the tries until the counter was read; the other run had 332, 83 x 4. They connect after 4 s, or 5 s if all of them trying at once filled the 17 places again. So a full backlog looks like a slow LB, not like a broken one.

#### TIME_WAIT
`wrk` with 50 connections for 5 s, 173372 requests, each with a new connection on both sides of the LB. Counted right after.

| Where | Connection | TIME_WAIT |
|---|---|---|
| loadgen | wrk -> LB | 30756 |
| lb | wrk -> LB | 1386 |
| lb | LB -> backends | 20 |
| web1, web2, web3 | LB -> backends | 13967, 13967, 13972 |

- TIME_WAIT stays on the side that closes first. The backend closes after its answer, and wrk usually closes before our FIN gets to it. The LB is almost never first. The health checks are: the master connects and closes, 3 times per second.
- The numbers stop at half of the port range, because `connect` takes the even ports first: all ports in the two lists are even. The LB has 28232 ports, so 14116 even ones for each backend, and wrk has 31988. After that the ports are used again, in two different ways:
  - LB -> backends: the TIME_WAIT is on the backend, so the port is free on the LB. The kernel of the backend accepts the new SYN over the old entry.
  - wrk -> LB: the TIME_WAIT is on loadgen, the side that connects. It can take the port again after 1 s only because `compose.yaml` sets `tcp_tw_reuse` to 1.
- If the LB closed first it would run out of ports, see Profile in [bench/README.md](../bench/README.md).
