/* Socketul de admin (C6): protocolul e in docs/admin-protocol.md */
#include <arpa/inet.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "admin.h"
#include "log.h"

static_assert(LB_ADMIN_PATH_LEN == sizeof(((struct sockaddr_un *)0)->sun_path),
              "admin path must fit sun_path");

/* 0 = calea e libera, -1 = nu pornim */
static int clear_stale_path(const struct sockaddr_un *sa)
{
    const char *path = sa->sun_path;
    struct stat st;
    if (lstat(path, &st) == -1) {
        if (errno == ENOENT) {
            return 0;
        }
        lb_log(LB_LOG_ERROR, "admin socket %s: %s", path, strerror(errno));
        return -1;
    }
    if (!S_ISSOCK(st.st_mode)) {
        lb_log(LB_LOG_ERROR, "admin socket %s: exists and is not a socket, not touching it", path);
        return -1;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd == -1) {
        lb_log(LB_LOG_ERROR, "admin socket: %s", strerror(errno));
        return -1;
    }
    int rc = connect(fd, (const struct sockaddr *)sa, sizeof *sa);
    int e = errno;
    close(fd);

    /* EAGAIN = backlog plin, deci cineva asculta */
    if (rc == 0 || e == EAGAIN) {
        lb_log(LB_LOG_ERROR, "admin socket in use: another master listens on %s", path);
        return -1;
    }
    if (e != ECONNREFUSED) {
        lb_log(LB_LOG_ERROR, "admin socket %s: %s", path, strerror(e));
        return -1;
    }
    lb_log(LB_LOG_WARN, "stale admin socket %s (previous master did not exit cleanly), removing it", path);
    if (unlink(path) == -1 && errno != ENOENT) {
        lb_log(LB_LOG_ERROR, "unlink %s: %s", path, strerror(errno));
        return -1;
    }
    return 0;
}

int lb_admin_open(struct lb_admin *a, const char *path)
{
    memset(a, 0, sizeof *a);
    a->lfd = -1;
    a->ep = -1;
    a->timeout_ms = LB_ADMIN_TIMEOUT_MS;
    for (int i = 0; i < LB_ADMIN_MAX_CLIENTS; i++) {
        a->clients[i].fd = -1;
    }

    size_t len = strlen(path);
    if (len == 0 || len >= sizeof a->path) {
        lb_log(LB_LOG_ERROR, "admin socket path must have 1..%zu characters", sizeof a->path - 1);
        return -1;
    }
    memcpy(a->path, path, len + 1);

    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    memcpy(sa.sun_path, path, len + 1);

    if (clear_stale_path(&sa) == -1) {
        return -1;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd == -1) {
        lb_log(LB_LOG_ERROR, "admin socket: %s", strerror(errno));
        return -1;
    }
    /* 0600 din prima clipa; chmod dupa bind ar lasa o fereastra */
    mode_t old = umask(0177);
    int rc = bind(fd, (const struct sockaddr *)&sa, sizeof sa);
    int e = errno;
    umask(old);
    if (rc == -1) {
        lb_log(LB_LOG_ERROR, "admin socket: bind %s: %s", path, strerror(e));
        close(fd);
        return -1;
    }

    struct stat st;
    if (listen(fd, LB_ADMIN_MAX_CLIENTS) == -1 || lstat(path, &st) == -1) {
        lb_log(LB_LOG_ERROR, "admin socket %s: %s", path, strerror(errno));
        unlink(path);
        close(fd);
        return -1;
    }
    a->dev = st.st_dev;
    a->ino = st.st_ino;
    a->lfd = fd;
    return 0;
}

int lb_admin_start(struct lb_admin *a, int ep, const struct lb_admin_ctx *ctx)
{
    a->ep = ep;
    a->ctx = *ctx;
    struct epoll_event ev = { .events = EPOLLIN, .data.fd = a->lfd };
    return epoll_ctl(ep, EPOLL_CTL_ADD, a->lfd, &ev);
}

static void client_close(struct lb_admin_client *c)
{
    close(c->fd);
    c->fd = -1;
}

/* un raspuns scurt, fara sa astepte dupa client */
static void refuse(int fd, const char *msg)
{
    ssize_t n = send(fd, msg, strlen(msg), MSG_DONTWAIT | MSG_NOSIGNAL);
    (void)n;
    close(fd);
}

__attribute__((format(printf, 2, 3)))
static void out(struct lb_admin_client *c, const char *fmt, ...)
{
    size_t room = sizeof c->out - c->out_len;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(c->out + c->out_len, room, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= room) {
        c->overflow = 1;
        return;
    }
    c->out_len += (size_t)n;
}

/* ERR inlocuieste orice linie de date scrisa pana acum */
__attribute__((format(printf, 2, 3)))
static void fail(struct lb_admin_client *c, const char *fmt, ...)
{
    char msg[LB_ADMIN_LINE_LEN + 128];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    c->out_len = 0;
    c->overflow = 0;
    out(c, "ERR %s\n", msg);
}

static const char *health_name(const struct lb_backend *b)
{
    return atomic_load_explicit(&b->health_state, memory_order_relaxed) == LB_HEALTH_UP ? "UP" : "DOWN";
}

/* starea vazuta de operator: adminul castiga, altfel health */
static const char *state_name(const struct lb_backend *b)
{
    switch (atomic_load_explicit(&b->admin_state, memory_order_relaxed)) {
    case LB_ADMIN_DISABLED: return "DISABLED";
    case LB_ADMIN_DRAIN:    return "DRAIN";
    default:                return health_name(b);
    }
}

/* name, addr, weight, in_use: le scrie doar threadul acesta, deci fara lock */
static void show_backends(struct lb_admin *a, struct lb_admin_client *c, const char *arg)
{
    (void)arg;
    for (int i = 0; i < LB_MAX_BACKENDS; i++) {
        const struct lb_backend *b = &a->ctx.shm->backends[i];
        if (!b->in_use) {
            continue;
        }
        char ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &b->addr.sin_addr, ip, sizeof ip);
        out(c, "name=%s addr=%s:%u state=%s health=%s weight=%u active=%u\n",
            b->name, ip, ntohs(b->addr.sin_port), state_name(b), health_name(b), b->weight,
            atomic_load_explicit(&b->active_conns, memory_order_relaxed));
    }
    out(c, "OK\n");
}

/* contoarele sunt citite acum, ratele sunt cele de la ultimul tick */
static void show_stats(struct lb_admin *a, struct lb_admin_client *c, const char *arg)
{
    (void)arg;
    out(c, "uptime_s=%lld generation=%llu workers=%d running=%d\n",
        (long long)(lb_now_ms() - a->ctx.stats->start_ms) / 1000,
        (unsigned long long)atomic_load_explicit(&a->ctx.shm->generation, memory_order_relaxed),
        a->ctx.sup->n, supervisor_running(a->ctx.sup));
    for (int i = 0; i < LB_MAX_BACKENDS; i++) {
        const struct lb_backend *b = &a->ctx.shm->backends[i];
        if (!b->in_use) {
            continue;
        }
        const struct lb_stats_slot *s = &a->ctx.stats->slot[i];
        out(c, "name=%s state=%s active=%u total=%llu cps=%.1f fails=%llu"
               " bytes_in=%llu bytes_out=%llu in_Bps=%.0f out_Bps=%.0f\n",
            b->name, state_name(b),
            atomic_load_explicit(&b->active_conns, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&b->total_conns, memory_order_relaxed), s->cps,
            (unsigned long long)atomic_load_explicit(&b->passive_failures, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&b->bytes_in, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&b->bytes_out, memory_order_relaxed),
            s->in_bps, s->out_bps);
    }
    out(c, "OK\n");
}

static const char *slot_state_name(int s)
{
    switch (s) {
    case LB_SLOT_RUNNING: return "RUNNING";
    case LB_SLOT_WAITING: return "WAITING";
    case LB_SLOT_GAVE_UP: return "GAVE_UP";
    default:              return "STOPPED";
    }
}

static void show_workers(struct lb_admin *a, struct lb_admin_client *c, const char *arg)
{
    (void)arg;
    int64_t now = lb_now_ms();
    for (int i = 0; i < a->ctx.sup->n; i++) {
        const struct lb_worker_slot *w = &a->ctx.sup->slots[i];
        const struct lb_worker_stats *ws = &a->ctx.shm->workers[i];
        int running = w->state == LB_SLOT_RUNNING;
        out(c, "worker=%d pid=%d state=%s uptime_s=%lld restarts=%u active=%u total=%llu\n",
            i, running ? (int)w->pid : 0, slot_state_name(w->state),
            running ? (long long)(now - w->started_ms) / 1000 : 0LL, w->restarts,
            atomic_load_explicit(&ws->active_conns, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&ws->total_conns, memory_order_relaxed));
    }
    out(c, "OK\n");
}

/* decizia 5: scriem doar admin_state, deci enable gaseste health_state real */
static void set_admin_state(struct lb_admin *a, struct lb_admin_client *c, const char *name, int state)
{
    for (int i = 0; i < LB_MAX_BACKENDS; i++) {
        struct lb_backend *b = &a->ctx.shm->backends[i];
        if (!b->in_use || strcmp(b->name, name) != 0) {
            continue;
        }
        const char *before = state_name(b);
        atomic_store_explicit(&b->admin_state, state, memory_order_relaxed);
        lb_log(LB_LOG_INFO, "admin: [%d] %s %s -> %s (uid %u, pid %d)",
               i, name, before, state_name(b), (unsigned)c->uid, (int)c->pid);
        out(c, "OK name=%s state=%s health=%s\n", name, state_name(b), health_name(b));
        return;
    }
    fail(c, "no such backend: %s", name);
}

static void cmd_disable(struct lb_admin *a, struct lb_admin_client *c, const char *name)
{
    set_admin_state(a, c, name, LB_ADMIN_DISABLED);
}

static void cmd_drain(struct lb_admin *a, struct lb_admin_client *c, const char *name)
{
    set_admin_state(a, c, name, LB_ADMIN_DRAIN);
}

static void cmd_enable(struct lb_admin *a, struct lb_admin_client *c, const char *name)
{
    set_admin_state(a, c, name, LB_ADMIN_ENABLED);
}

static void cmd_reload(struct lb_admin *a, struct lb_admin_client *c, const char *arg)
{
    (void)arg;
    char err[LB_CONFIG_ERR_LEN] = "";
    lb_log(LB_LOG_INFO, "admin: reload requested (uid %u, pid %d)", (unsigned)c->uid, (int)c->pid);
    if (a->ctx.reload(a->ctx.reload_arg, err, sizeof err) != 0) {
        fail(c, "%s", err);
        return;
    }
    out(c, "OK generation=%llu\n",
        (unsigned long long)atomic_load_explicit(&a->ctx.shm->generation, memory_order_relaxed));
}

static const struct {
    const char *verb;
    const char *noun;       /* NULL = al doilea cuvant e un argument */
    int         words;
    const char *usage;
    void      (*run)(struct lb_admin *a, struct lb_admin_client *c, const char *arg);
} commands[] = {
    { "show",    "backends", 2, "show backends",  show_backends },
    { "show",    "stats",    2, "show stats",     show_stats },
    { "show",    "workers",  2, "show workers",   show_workers },
    { "disable", NULL,       2, "disable <name>", cmd_disable },
    { "drain",   NULL,       2, "drain <name>",   cmd_drain },
    { "enable",  NULL,       2, "enable <name>",  cmd_enable },
    { "reload",  NULL,       1, "reload",         cmd_reload },
};

static void run_command(struct lb_admin *a, struct lb_admin_client *c, size_t len)
{
    if (memchr(c->in, '\0', len) != NULL) {
        fail(c, "NUL byte in command");
        return;
    }
    char *tok[3] = { NULL, NULL, NULL };
    int n = 0;
    char *save = NULL;
    for (char *t = strtok_r(c->in, " \t\r", &save); t != NULL && n < 3; t = strtok_r(NULL, " \t\r", &save)) {
        tok[n++] = t;
    }

    for (size_t i = 0; n > 0 && i < sizeof commands / sizeof commands[0]; i++) {
        if (strcmp(tok[0], commands[i].verb) != 0) {
            continue;
        }
        if (commands[i].noun != NULL && (n < 2 || strcmp(tok[1], commands[i].noun) != 0)) {
            continue;
        }
        if (n != commands[i].words) {
            fail(c, "usage: %s", commands[i].usage);
            return;
        }
        commands[i].run(a, c, tok[1]);
        if (c->overflow) {
            fail(c, "response too long");
        }
        return;
    }
    fail(c, "unknown command, use: show backends|stats|workers, disable|drain|enable <name>, reload");
}

static void client_flush(struct lb_admin *a, struct lb_admin_client *c)
{
    while (c->out_off < c->out_len) {
        ssize_t n = send(c->fd, c->out + c->out_off, c->out_len - c->out_off, MSG_NOSIGNAL);
        if (n >= 0) {
            c->out_off += (size_t)n;
            continue;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN) {
            struct epoll_event ev = { .events = EPOLLOUT, .data.fd = c->fd };
            if (epoll_ctl(a->ep, EPOLL_CTL_MOD, c->fd, &ev) == 0) {
                return;
            }
        }
        /* EPIPE: clientul a plecat */
        break;
    }
    client_close(c);
}

static void client_read(struct lb_admin *a, struct lb_admin_client *c)
{
    for (;;) {
        ssize_t n = read(c->fd, c->in + c->in_len, sizeof c->in - c->in_len);
        if (n == -1) {
            if (errno == EINTR) {
                continue;
            }
            if (errno != EAGAIN) {
                client_close(c);
            }
            return;
        }
        if (n == 0) {
            if (c->in_len == 0) {
                client_close(c);
                return;
            }
            /* "disable web12" taiat la "disable web1" nu are voie sa ruleze */
            fail(c, "incomplete command, no newline");
            break;
        }
        char *nl = memchr(c->in + c->in_len, '\n', (size_t)n);
        c->in_len += (size_t)n;
        if (nl != NULL) {
            *nl = '\0';
            run_command(a, c, (size_t)(nl - c->in));
            break;
        }
        if (c->in_len == sizeof c->in) {
            fail(c, "line too long, at most %d bytes", LB_ADMIN_LINE_LEN);
            break;
        }
    }
    c->replying = 1;
    client_flush(a, c);
}

static struct lb_admin_client *find_client(struct lb_admin *a, int fd)
{
    for (int i = 0; i < LB_ADMIN_MAX_CLIENTS; i++) {
        if (a->clients[i].fd == fd) {
            return &a->clients[i];
        }
    }
    return NULL;
}

static void accept_clients(struct lb_admin *a)
{
    for (;;) {
        int fd = accept4(a->lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd == -1) {
            if (errno == EINTR || errno == ECONNABORTED) {
                continue;
            }
            if (errno != EAGAIN) {
                lb_log(LB_LOG_ERROR, "admin: accept: %s", strerror(errno));
            }
            return;
        }

        struct ucred cred;
        socklen_t len = sizeof cred;
        if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == -1) {
            lb_log(LB_LOG_ERROR, "admin: SO_PEERCRED: %s", strerror(errno));
            close(fd);
            continue;
        }
        if (cred.uid != 0 && cred.uid != geteuid()) {
            lb_log(LB_LOG_WARN, "admin: uid %u (pid %d) refused", (unsigned)cred.uid, (int)cred.pid);
            refuse(fd, "ERR permission denied\n");
            continue;
        }

        struct lb_admin_client *c = find_client(a, -1);
        if (c == NULL) {
            refuse(fd, "ERR busy, too many admin clients\n");
            continue;
        }
        struct epoll_event ev = { .events = EPOLLIN, .data.fd = fd };
        if (epoll_ctl(a->ep, EPOLL_CTL_ADD, fd, &ev) == -1) {
            lb_log(LB_LOG_ERROR, "admin: epoll_ctl: %s", strerror(errno));
            close(fd);
            continue;
        }
        c->fd = fd;
        c->pid = cred.pid;
        c->uid = cred.uid;
        c->deadline_ms = lb_now_ms() + a->timeout_ms;
        c->replying = 0;
        c->overflow = 0;
        c->in_len = 0;
        c->out_len = 0;
        c->out_off = 0;
    }
}

int lb_admin_event(struct lb_admin *a, int fd)
{
    if (fd == a->lfd) {
        accept_clients(a);
        return 1;
    }
    struct lb_admin_client *c = find_client(a, fd);
    if (c == NULL) {
        return 0;
    }
    if (c->replying) {
        client_flush(a, c);
    } else {
        client_read(a, c);
    }
    return 1;
}

void lb_admin_tick(struct lb_admin *a)
{
    int64_t now = lb_now_ms();
    for (int i = 0; i < LB_ADMIN_MAX_CLIENTS; i++) {
        struct lb_admin_client *c = &a->clients[i];
        if (c->fd == -1 || c->deadline_ms > now) {
            continue;
        }
        if (c->replying) {
            client_close(c);
        } else {
            refuse(c->fd, "ERR timeout\n");
            c->fd = -1;
        }
    }
}

long lb_admin_next_timeout_ms(const struct lb_admin *a)
{
    int64_t now = lb_now_ms();
    long best = -1;
    for (int i = 0; i < LB_ADMIN_MAX_CLIENTS; i++) {
        if (a->clients[i].fd == -1) {
            continue;
        }
        int64_t left = a->clients[i].deadline_ms - now;
        if (left < 0) {
            left = 0;
        }
        if (best == -1 || left < best) {
            best = (long)left;
        }
    }
    return best;
}

void lb_admin_close(struct lb_admin *a)
{
    for (int i = 0; i < LB_ADMIN_MAX_CLIENTS; i++) {
        if (a->clients[i].fd != -1) {
            client_close(&a->clients[i]);
        }
    }
    if (a->lfd == -1) {
        return;
    }
    struct stat st;
    if (lstat(a->path, &st) == 0 && st.st_dev == a->dev && st.st_ino == a->ino &&
        unlink(a->path) == -1) {
        lb_log(LB_LOG_ERROR, "unlink %s: %s", a->path, strerror(errno));
    }
    close(a->lfd);
    a->lfd = -1;
}
