/* D3 relay: client <-> LB <-> backend.
 *
 * Connecting: the client is not read until the backend answers (D6).
 * Each direction: read 0 -> EOF -> flush buffer -> shutdown(other, SHUT_WR).
 * Pair closes when both sides got SHUT_WR, or on any error.
 * Buffer pending -> don't read the source (back-pressure).
 * 2 x 64 KiB per pair, but only the pages that got data use memory.
 * Worst case ~1.2 GiB for 10k pairs.
 */
#include "relay.h"

#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "log.h"
#include "net.h"
#include "worker.h"

#ifndef RELAY_BUF       /* bench/: make DEFS=-DRELAY_BUF=4096 */
#define RELAY_BUF 65536
#endif

/* pending bytes: data[off, len) */
struct buf {
    size_t len;
    size_t off;
    char data[RELAY_BUF];
};

struct lb_endpoint {
    struct lb_pair *pair;
    int fd;
    int eof;            /* peer sent FIN */
    int shut_wr;        /* we sent FIN */
    int in_epoll;
    uint32_t events;    /* registered in epoll */
};

struct lb_pair {
    int ep;
    int closed;
    int connecting;
    int bidx;           /* backend slot we hold, -1 = none */
    int tries;
    uint64_t tried;     /* backends already tried for this client */
    struct sockaddr_in caddr;
    struct lb_worker *w;
    struct lb_timer timer;
    int waiting;        /* we sent it bytes and got none back yet */
    struct lb_endpoint client;
    struct lb_endpoint backend;
    struct lb_pair *next_dead;
    struct lb_pair *prev, *next;
    struct buf c2b;     /* last, see new_pair */
    struct buf b2c;
};

/* closed in this batch, freed after it */
static struct lb_pair *dead;
/* open pairs, for the drain */
static struct lb_pair *live;
static int n_live;

static struct lb_endpoint *other(struct lb_endpoint *e)
{
    struct lb_pair *p = e->pair;
    return e == &p->client ? &p->backend : &p->client;
}

/* buffer filled from e */
static struct buf *buf_from(struct lb_endpoint *e)
{
    struct lb_pair *p = e->pair;
    return e == &p->client ? &p->c2b : &p->b2c;
}

static uint32_t wanted(struct lb_endpoint *e)
{
    /* the client keeps 0: ERR and HUP are reported anyway */
    if (e->pair->connecting)
        return e == &e->pair->backend ? EPOLLOUT : 0;
    uint32_t ev = 0;
    const struct buf *out = buf_from(e);
    const struct buf *in = buf_from(other(e));
    if (!e->eof && out->len == 0)
        ev |= EPOLLIN;
    if (in->off < in->len)
        ev |= EPOLLOUT;
    return ev;
}

static void endpoint_close(struct lb_endpoint *e)
{
    if (e->fd == -1)
        return;
    close(e->fd);       /* the only fd of this socket, so epoll drops it too */
    e->fd = -1;
    e->in_epoll = 0;
}

/* only place that gives a backend back */
static void drop_backend(struct lb_pair *p)
{
    endpoint_close(&p->backend);
    if (p->bidx >= 0)
        lb_backend_release(&p->w->table, p->bidx);
    p->bidx = -1;
}

/* only place that closes a pair */
static void pair_close(struct lb_pair *p)
{
    if (p->closed)
        return;
    p->closed = 1;
    lb_timer_stop(&p->timer);
    drop_backend(p);
    endpoint_close(&p->client);
    atomic_fetch_sub_explicit(&p->w->table.shm->workers[p->w->idx].active_conns,
                              1, memory_order_relaxed);
    if (p->prev != NULL)
        p->prev->next = p->next;
    else
        live = p->next;
    if (p->next != NULL)
        p->next->prev = p->prev;
    n_live--;
    p->next_dead = dead;
    dead = p;
}

int lb_relay_live(void)
{
    return n_live;
}

void lb_relay_close_all(void)
{
    while (live != NULL)
        pair_close(live);
}

void lb_relay_reap(void)
{
    while (dead != NULL) {
        struct lb_pair *p = dead;
        dead = p->next_dead;
        free(p);
    }
}

/* bytes moved: push the idle deadline back */
static void touch(struct lb_pair *p)
{
    lb_timer_start(&p->w->idleq, &p->timer, p->w->now);
}

/* MSG_NOSIGNAL: EPIPE instead of SIGPIPE */
static int flush(struct buf *b, struct lb_endpoint *to)
{
    struct lb_pair *p = to->pair;
    while (b->off < b->len) {
        ssize_t n = send(to->fd, b->data + b->off, b->len - b->off, MSG_NOSIGNAL);
        if (n == -1) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return 0;
            return -1;
        }
        b->off += (size_t)n;
        touch(p);
        if (to == &p->backend)
            p->waiting = 1;
    }
    b->off = b->len = 0;
    return 0;
}

/* from -> to, then pass the EOF on */
static int pump(struct lb_endpoint *from, struct lb_endpoint *to)
{
    struct buf *b = buf_from(from);
    if (flush(b, to) == -1)
        return -1;
    if (from->eof && b->len == 0 && !to->shut_wr) {
        /* the other direction is done: the pair closes now, close sends the FIN */
        if (!from->shut_wr && shutdown(to->fd, SHUT_WR) == -1)
            return -1;
        to->shut_wr = 1;
    }
    return 0;
}

/* one read per event, LT reports again if more */
static int fill(struct lb_endpoint *e)
{
    struct buf *b = buf_from(e);
    ssize_t n;
    do {
        n = recv(e->fd, b->data, sizeof b->data, 0);
    } while (n == -1 && errno == EINTR);
    if (n == 0) {
        e->eof = 1;
        return 0;
    }
    if (n == -1)
        return (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
    b->len = (size_t)n;
    b->off = 0;
    /* bytes_out: sent to the backend, bytes_in: received from it */
    struct lb_pair *p = e->pair;
    touch(p);
    if (e == &p->backend)
        p->waiting = 0;
    struct lb_backend *bk = &p->w->table.shm->backends[p->bidx];
    atomic_fetch_add_explicit(e == &p->client ? &bk->bytes_out : &bk->bytes_in,
                              (uint64_t)n, memory_order_relaxed);
    return 0;
}

static int update_interest(struct lb_endpoint *e)
{
    if (!e->in_epoll)
        return 0;
    uint32_t want = wanted(e);
    /* both FINs done on this fd: EPOLLHUP would be reported forever */
    if (want == 0 && e->eof && e->shut_wr) {
        if (epoll_ctl(e->pair->ep, EPOLL_CTL_DEL, e->fd, NULL) == -1)
            return -1;
        e->in_epoll = 0;
        return 0;
    }
    if (want == e->events)
        return 0;
    struct epoll_event ev = { .events = want, .data.ptr = e };
    if (epoll_ctl(e->pair->ep, EPOLL_CTL_MOD, e->fd, &ev) == -1)
        return -1;
    e->events = want;
    return 0;
}

static void on_connect(struct lb_pair *p);

void lb_relay_on_event(struct lb_endpoint *e, uint32_t events)
{
    struct lb_pair *p = e->pair;
    if (p->closed)
        return;
    if (p->connecting) {
        if (e == &p->backend)
            on_connect(p);
        else if (events & (EPOLLERR | EPOLLHUP))
            pair_close(p);      /* client gave up */
        return;
    }
    struct lb_endpoint *o = other(e);

    if (events & EPOLLERR)
        goto fail;
    if ((events & (EPOLLIN | EPOLLHUP)) && !e->eof && buf_from(e)->len == 0)
        if (fill(e) == -1)
            goto fail;

    if (pump(e, o) == -1 || pump(o, e) == -1)
        goto fail;

    if (e->shut_wr && o->shut_wr) {
        pair_close(p);
        return;
    }
    if (update_interest(e) == -1 || update_interest(o) == -1)
        goto fail;
    return;

fail:
    pair_close(p);
}

static int add(struct lb_endpoint *e)
{
    e->events = wanted(e);
    struct epoll_event ev = { .events = e->events, .data.ptr = e };
    if (epoll_ctl(e->pair->ep, EPOLL_CTL_ADD, e->fd, &ev) == -1)
        return -1;
    e->in_epoll = 1;
    return 0;
}

/* 0 = under way, the result comes with EPOLLOUT. -1 with errno. */
static int start_connect(struct lb_pair *p, const struct sockaddr_in *to)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd == -1)
        return -1;
    p->backend.fd = fd;
    if (connect(fd, (const struct sockaddr *)to, sizeof *to) == -1
        && errno != EINPROGRESS)
        return -1;
    p->connecting = 1;
    lb_timer_start(&p->w->connectq, &p->timer, p->w->now);
    return add(&p->backend);
}

/* the errors that are about us, not about the backend */
static int local_error(int err)
{
    return err == EMFILE || err == ENFILE || err == ENOBUFS || err == ENOMEM
        || err == ENOSPC || err == EADDRNOTAVAIL;
}

/* gives the backend back after a failed connect. -1 = do not try another */
static int connect_error(struct lb_pair *p, int err)
{
    struct lb_table *t = &p->w->table;
    int i = p->bidx;
    drop_backend(p);
    if (local_error(err)) {
        lb_log(LB_LOG_ERROR, "connect %s: %s", t->name[i], strerror(err));
        return -1;
    }
    /* per connection, so DEBUG; the DOWN transition is logged by the health checker */
    lb_log(LB_LOG_DEBUG, "connect %s: %s", t->name[i], strerror(err));
    atomic_fetch_add_explicit(&t->shm->backends[i].passive_failures,
                              1, memory_order_relaxed);
    return 0;
}

/* picks a backend not tried yet and starts the connect. -1 = none left */
static int next_backend(struct lb_pair *p)
{
    struct lb_worker *w = p->w;
    if (lb_worker_refresh(w) == -1 || w->ops == NULL)
        return -1;
    while (p->tries < LB_CONNECT_TRIES) {
        int i = w->ops->pick(w->sched, &w->table, &p->caddr, p->tried);
        if (i == -1)
            return -1;
        p->tries++;
        p->tried |= (uint64_t)1 << i;
        p->bidx = i;
        lb_backend_acquire(&w->table, i);
        if (start_connect(p, &w->table.addr[i]) == 0)
            return 0;
        if (connect_error(p, errno) == -1)
            return -1;
    }
    return -1;
}

/* nothing was sent yet, so another backend can take the client */
static void connect_failed(struct lb_pair *p, int err)
{
    if (connect_error(p, err) == -1 || next_backend(p) == -1)
        pair_close(p);
}

/* writable does not mean connected: SO_ERROR has the result */
static void on_connect(struct lb_pair *p)
{
    int err = 0;
    socklen_t len = sizeof err;
    if (getsockopt(p->backend.fd, SOL_SOCKET, SO_ERROR, &err, &len) == -1)
        err = errno;
    if (err != 0) {
        connect_failed(p, err);
        return;
    }
    struct lb_worker *w = p->w;
    p->connecting = 0;
    lb_backend_connected(&w->table, p->bidx);
    atomic_fetch_add_explicit(&w->table.shm->workers[w->idx].total_conns,
                              1, memory_order_relaxed);
    touch(p);
    if (update_interest(&p->client) == -1 || update_interest(&p->backend) == -1)
        pair_close(p);
}

/* No retry: a silent backend already has bytes from this client. An idle
 * client with nothing sent is not the fault of the backend. */
static void idle_timeout(struct lb_pair *p)
{
    struct lb_table *t = &p->w->table;
    if (p->waiting) {
        lb_log(LB_LOG_WARN, "idle timeout: %s did not answer in %ld ms",
               t->name[p->bidx], p->w->idleq.ms);
        atomic_fetch_add_explicit(&t->shm->backends[p->bidx].passive_failures,
                                  1, memory_order_relaxed);
    } else {
        lb_log(LB_LOG_DEBUG, "idle timeout: closing the client of %s", t->name[p->bidx]);
    }
    pair_close(p);
}

/* lbctl disable also cuts the open connections, drain lets them finish.
 * The master writes only admin_state, so we have to look at it. */
static void cut_disabled(struct lb_worker *w)
{
    int cut = 0;
    struct lb_pair *next;
    for (struct lb_pair *p = live; p != NULL; p = next) {
        next = p->next;
        if (!lb_table_disabled(&w->table, p->bidx))
            continue;
        if (p->connecting) {        /* nothing sent, so it can still move */
            drop_backend(p);
            if (next_backend(p) == 0)
                continue;
        }
        pair_close(p);
        cut++;
    }
    if (cut > 0)
        lb_log(LB_LOG_INFO, "backend disabled, %d open connections closed", cut);
}

void lb_relay_expire(struct lb_worker *w)
{
    if (w->now >= w->admin_at) {
        cut_disabled(w);
        w->admin_at = w->now + LB_ADMIN_MS;
    }
    struct lb_timer *t;
    while ((t = lb_timer_expired(&w->connectq, w->now)) != NULL)
        connect_failed(t->owner, ETIMEDOUT);
    while ((t = lb_timer_expired(&w->idleq, w->now)) != NULL)
        idle_timeout(t->owner);
}

int64_t lb_relay_next_deadline(const struct lb_worker *w)
{
    if (live == NULL)
        return -1;
    int64_t at = w->admin_at;
    if (w->connectq.head != NULL && w->connectq.head->at < at)
        at = w->connectq.head->at;
    if (w->idleq.head != NULL && w->idleq.head->at < at)
        at = w->idleq.head->at;
    return at;
}

/* calloc would also zero both buffers, for every connection */
static struct lb_pair *new_pair(void)
{
    struct lb_pair *p = malloc(sizeof *p);
    if (p == NULL)
        return NULL;
    memset(p, 0, offsetof(struct lb_pair, c2b));
    p->c2b.len = p->c2b.off = 0;
    p->b2c.len = p->b2c.off = 0;
    return p;
}

struct lb_pair *lb_pair_open(int ep, int cfd, struct lb_worker *w,
                             const struct sockaddr_in *client)
{
    struct lb_pair *p = new_pair();
    if (p == NULL) {
        close(cfd);
        return NULL;
    }
    p->ep = ep;
    p->w = w;
    p->bidx = -1;
    p->caddr = *client;
    p->timer.owner = p;
    p->client.pair = p;
    p->client.fd = cfd;
    p->backend.pair = p;
    p->backend.fd = -1;

    atomic_fetch_add_explicit(&w->table.shm->workers[w->idx].active_conns,
                              1, memory_order_relaxed);
    p->next = live;
    if (live != NULL)
        live->prev = p;
    live = p;
    n_live++;

    p->connecting = 1;
    if (add(&p->client) == -1) {
        lb_log(LB_LOG_ERROR, "epoll_ctl ADD: %s", strerror(errno));
        pair_close(p);
        return NULL;
    }
    if (next_backend(p) == -1) {
        pair_close(p);      /* no backend: client sees the close right away */
        return NULL;
    }
    return p;
}
