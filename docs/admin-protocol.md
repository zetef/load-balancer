# Admin protocol (C6, C7)

The master listens on an `AF_UNIX` `SOCK_STREAM` socket at the path from `admin_socket` (default `/tmp/lb.sock`). `lbctl` is the normal client; `socat` works too:

    echo 'show backends' | socat - UNIX-CONNECT:/tmp/lb.sock

## Request

One connection = one command = one line ended by `\n`, at most 512 bytes. Words are separated by spaces or tabs. Anything after the first `\n` is ignored. A line cut before the `\n` is never executed.

    show backends | show stats | show workers
    disable <name> | drain <name> | enable <name>
    reload

## Response

Zero or more data lines, then exactly one status line, then the master closes.

- Data line: `key=value` pairs separated by one space, never padded. New keys may be added, so parse by key, not by position.
- Status line: `OK`, or `OK` followed by `key=value` pairs, or `ERR <message>`. After `ERR` there are no data lines.
- No status line means the answer was cut.

## Commands

| Command | Answer |
|---|---|
| `show backends` | one line per backend in the current config: `name addr state health weight active` |
| `show stats` | first one line for the LB: `uptime_s generation workers running`, then one line per backend: `name state active total cps fails bytes_in bytes_out in_Bps out_Bps` |
| `show workers` | one line per slot: `worker pid state uptime_s restarts active total` |
| `disable <name>` | `admin_state = DISABLED`, `OK name= state= health=` |
| `drain <name>` | `admin_state = DRAIN`, same answer |
| `enable <name>` | `admin_state = ENABLED`, same answer; `state` is the real health, so a dead backend shows `DOWN` |
| `reload` | same as SIGHUP: `OK generation=<n>` or `ERR <file>:<line>: <message>` |

- `state` is what the operator cares about: `DISABLED` or `DRAIN` if set, otherwise the health (`UP` or `DOWN`). `health` is always the health checker's result (decision 5).
- Worker `state`: `RUNNING`, `WAITING` (restart scheduled), `GAVE_UP` (crash loop), `STOPPED`.
- `active` is the current value, `total`, `fails`, `bytes_in`, `bytes_out` only grow. `bytes_out` = sent to the backend, `bytes_in` = received from it. The values are read one by one, not as one snapshot.
- `cps` (new connections per second), `in_Bps` and `out_Bps` (bytes per second) are computed by the master once per second from the difference of the counters and the time that really passed (`CLOCK_MONOTONIC`). Every client sees the same rates. A new backend starts at 0, also in a reused slot.
- `workers` is the number of slots from the config, `running` is how many run now.
- `disable` and `drain` both stop new connections. `disable` also cuts the open ones, at most 500 ms later (each worker looks at `admin_state` twice a second while it has connections). `drain` lets them finish.
- `reload` ignores the fields that need a restart (decision 15); the warnings are only in the master log.

Example:

    -> show backends
    <- name=web1 addr=127.0.0.1:9001 state=UP health=UP weight=1 active=3
    <- name=web2 addr=127.0.0.1:9002 state=DISABLED health=DOWN weight=1 active=0
    <- OK
    -> disable web9
    <- ERR no such backend: web9

## Limits

| Limit | Value | Answer |
|---|---|---|
| Clients at the same time | 8 | `ERR busy, too many admin clients` |
| Line length | 512 bytes | `ERR line too long, at most 512 bytes` |
| Whole conversation | 5 s | `ERR timeout` |
| Peer uid (`SO_PEERCRED`) | the master's uid or root | `ERR permission denied` |

## lbctl

    lbctl [-s <socket>] [-r] <command>

Prints an aligned table; `-r` prints the raw data lines, for scripts. Exit status: 0 = `OK`, 1 = `ERR`, 2 = no answer (master not running, no permission, timeout) or wrong usage.
