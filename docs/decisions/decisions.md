# Design decisions (S2)
1 to 13 come from the open questions in the shm contract. 14 is about how the master starts a worker.

## 1. Max number of backends
The shm region has a fixed size, so the backend table is a fixed array.
Picked: 64 (LB_MAX_BACKENDS). The region stays small. The parser rejects a config with more than 64 backends. More later means a new layout and a new version.

## 2. Slots on reload
Open connections decrement active_conns of the slot they used, so a backend must not move.
Picked: an in_use flag per slot, so a backend keeps its index. A removed slot is reused only when its active_conns is 0. Every loop skips slots with in_use == 0.

## 3. Round-robin cursor
Picked: one cursor per worker, in its own memory (no rr_cursor in shm).
Workers don't fight over one cache line. Inside a worker the rotation is exact, across workers it is only roughly even.

## 4. Weights
Picked: only round-robin uses the weight. Least-conn and IP hash ignore it (we say this in lb.conf.example).
The field is already in the struct, so using it later does not change the layout.

## 5. Admin state and health state
A backend can be DOWN and DISABLED at the same time, and after lbctl enable it must show its real health (FR-6).
Picked: two atomic fields. health_state (UP/DOWN) is written by the health checker, admin_state (ENABLED/DISABLED/DRAIN) by the admin socket.
A backend is picked only if it is ENABLED and UP. One writer per field, so they never overwrite each other.

## 6. IPv4 only
The requirements only ask for IPv4.
Picked: struct sockaddr_in. Smaller and simpler. IPv6 later means a new layout and a new version.

## 7. Mutex when a process dies holding it
kill -9 on a worker (FR-8) must not block everyone else.
Picked: a robust, process-shared mutex. Only the master writes under the lock, workers lock only to copy the table.
If a worker dies holding the lock it was only reading, so the next one gets EOWNERDEAD, calls pthread_mutex_consistent() and goes on. ENOTRECOVERABLE means a bug: log it and exit.

## 8. Cache line alignment
Two backends on the same 64 byte cache line cause false sharing between cores.
Picked: _Alignas(64) on struct lb_backend now. It costs a few KiB of padding. In D8 we can measure with and without it.

## 9. Who deletes the shm region
Picked: the master unlinks it on a clean shutdown, and at start it removes an old region if no master is running.
So after a crash you just start it again. How we detect a stale region we decide in C2.

## 10. Worker copy of the table
Picked: when generation changes, the worker copies name, addr, weight and in_use under the lock. health_state, admin_state and the counters are atomic and read live.
No lock on the hot path and no half written address.

## 11. Per-worker stats
Picked: one stats slot per worker index, plus counters per backend.
Each worker writes only its own slot. The master resets the slot when it restarts that worker.

## 12. Lock-free atomics
Atomics work between processes only if they are lock-free.
Picked: static_assert(ATOMIC_INT_LOCK_FREE == 2) and static_assert(ATOMIC_LONG_LOCK_FREE == 2). If they are not lock-free, the build fails.

## 13. Type of in_use
Picked: a plain uint32_t, used only under the lock (same as decision 10). One sync rule per field, not two.

## 14. How the master starts a worker
The master does fork + exec of lb for every worker (C3).
Picked: argv:

    lb --worker <index> --listen <ip:port> --shm <name> --connect-timeout <ms> --idle-timeout <ms>

You can see it with ps -o args and start a worker by hand. The worker does not read lb.conf, so a restarted worker can't get a newer config than the others. Timeouts are read once at start. Reload changes only backends, weights and the algorithm.

## 15. Reload rules
Reload (SIGHUP) changes only backends, weights and the algorithm (decision 14).
Picked:
- listen, workers, timeouts and admin_socket need a restart. If they change, the master logs "needs a restart, ignored", keeps the old value and applies the rest.
- A kept backend (same name) keeps its slot. A new address for a kept name is changed in place: new connections use it, old ones finish on the old one.
- A removed slot gets in_use 0 and is not reused in the same reload, even with active_conns 0. A later reload can reuse it only when active_conns is 0 (decision 2).
- A backend removed and added again while its old slot still has connections gets a new slot.
- If an added backend finds no free slot, the whole reload is refused and nothing in shm changes.

## 16. Stop and the double signal
Ctrl-C sends SIGINT to the whole foreground process group, and systemd sends SIGTERM to the whole cgroup, so a worker could get two stop signals.
Picked:
- Each worker gets its own process group (setpgid(0, 0) in the child before exec). Ctrl-C reaches only the master, which sends one SIGTERM to each worker.
- The master waits for the workers up to a stop deadline of 10 s (longer than the 5 s worker drain), then sends SIGKILL to the ones left. A second SIGTERM or SIGINT to the master sends SIGKILL right away.
- The worker treats any number of SIGTERM/SIGINT as one drain request (D7).
- With systemd: KillMode=mixed and TimeoutStopSec above 10 s.

## 17. Admin socket
The protocol is in docs/admin-protocol.md.
Picked:
- One command per connection, key=value lines, then one OK or ERR line. lbctl draws the tables, tests read the raw lines.
- The master opens the admin socket before the shm region. If another master answers on that path, the new one exits and the running region is not touched (this closes decision 9). On exit the path is removed last, after the region.
- A leftover socket is removed only if connect says ECONNREFUSED. A file that is not a socket is never removed.
- Access: mode 0600 (umask around bind, before any thread exists) plus a SO_PEERCRED check, only the master's uid or root. For a shared machine put admin_socket in a private directory (0700), not in /tmp.
- disable, drain and enable write only admin_state (decision 5), so enable shows the real health.
- The admin state survives a reload if the backend keeps its name. A backend removed and added again starts ENABLED.

## 18. Logging
Every process writes its log lines through lb_log (src/common/log.c).
Picked:
- One event = one line = one write(2) on fd 2: `<UTC time>Z <LEVEL> <role>[<pid>] <message>`. At most 1024 bytes, longer lines are cut and end in "...".
- Default is stderr. With log_file the master opens the file with O_APPEND and puts it on fd 2 with dup2, so the workers inherit it and need no option for it.
- The worker gets one more argument, after the ones from decision 14: `--log-level error|warn|info|debug`. It is optional, the default is info.
- log_level and log_file need a restart, like the fields from decision 15.
- ERROR = needs a human (worker died, reload rejected), WARN = handled (backend DOWN), INFO = state changes, DEBUG = per check and per connection. A failed connect in the worker is DEBUG, because there can be thousands per second; the fails counter and the DOWN line show it at INFO.
- log_file is opened after the admin socket, so a second master shows its error in the terminal and not in the log of the first one.
- Rotation: only copytruncate, nobody reopens the file.
- stdout is used only by lb --check.

## 19. Timeouts and failover in the worker
Written in D6, the numbers come from the config (decision 14).
Picked:
- connect() is non-blocking. The result comes with EPOLLOUT and is read with SO_ERROR. Until then the client is not read, so no byte is lost if the backend changes.
- A refused or timed out connect goes to another backend, at most 3 tries per client, never the same backend twice. After the last one the client is closed.
- Once a byte went to a backend there is no retry: we don't know if the request was executed.
- One timerfd per worker and two lists, one for connect and one for idle. All the entries of a list have the same duration, so adding at the tail keeps it sorted and no heap is needed. A timerfd per connection would cost one more fd and a syscall for every read.
- Any byte in any direction pushes the idle deadline back. The timer is only moved earlier, so sometimes the worker wakes up once for nothing.
- Expired pairs are handled after the epoll batch, not inside it: the batch can still hold an event for the old fd.
- passive_failures grows for a refused connect, a connect timeout and a backend that got bytes and stayed silent until the idle timeout. It does not grow for a client that stays silent, or for our own errors (no more fds or local ports). It is only a statistic, the health checker alone decides UP and DOWN (decision 5).
- total_conns counts only connects that worked. active_conns also has the ones in progress, so leastconn sees them.

## 20. Sharing the port between workers
Measured with `make herd && ./herd shared|exclusive|reuseport`: 4 processes, 1000 connections one after another, 5 runs.

| Listening socket | Accepts that got EAGAIN | Connections per process |
|---|---|---|
| one, inherited through fork | 992-1744 | uneven, 505-880 for the busiest |
| one, with EPOLLEXCLUSIVE | 0 | 999-1000 for one process |
| one per process, SO_REUSEPORT | 0 | 227-270 each |

Picked:
- SO_REUSEPORT, one socket per worker. Nobody wakes up for nothing and the kernel spreads the connections by a hash of the addresses and ports.
- EPOLLEXCLUSIVE also removes the useless wake-ups, but at low traffic the same process is always the one woken.
- The hash does not know which worker is busy. A connection waits in the queue of its worker even if another one is free.
- When a worker drains, the connections still in its accept queue get a reset. With 48 clients all the time and 33 SIGTERMs: 34 resets, all in the first 0.5 ms, next to 1.9 million answered requests. We accept this. net.ipv4.tcp_migrate_req=1 (Linux 5.14) would move them to another worker, but it is a setting of the machine, not of the program.
