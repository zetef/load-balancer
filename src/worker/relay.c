/* D3 relay: client <-> LB <-> backend.
 *
 * Each direction: read 0 -> EOF -> flush buffer -> shutdown(other, SHUT_WR).
 * Pair closes when both sides got SHUT_WR, or on any error.
 * Buffer pending -> don't read the source (back-pressure).
 * 2 x 16 KiB per pair, ~320 MiB for 10k pairs.
 */
#include "relay.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "net.h"

#define RELAY_BUF 16384

/* pending bytes: data[off, len) */
struct buf {
    char data[RELAY_BUF];
    size_t len;
    size_t off;
};

struct lb_endpoint {
    struct lb_pair *pair;
    int fd;
    int eof;            /* peer sent FIN */
    int shut_wr;        /* we sent FIN */
    uint32_t events;    /* registered in epoll */
};

struct lb_pair {
    int ep;
    int closed;
    struct lb_endpoint client;
    struct lb_endpoint backend;
    struct buf c2b;
    struct buf b2c;
    struct lb_pair *next_dead;
};

/* closed in this batch, freed after it */
static struct lb_pair *dead;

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
    uint32_t ev = 0;
    const struct buf *out = buf_from(e);
    const struct buf *in = buf_from(other(e));
    if (!e->eof && out->len == 0)
        ev |= EPOLLIN;
    if (in->off < in->len)
        ev |= EPOLLOUT;
    return ev;
}

/* only place that closes a pair */
static void pair_close(struct lb_pair *p)
{
    if (p->closed)
        return;
    p->closed = 1;
    epoll_ctl(p->ep, EPOLL_CTL_DEL, p->client.fd, NULL);
    epoll_ctl(p->ep, EPOLL_CTL_DEL, p->backend.fd, NULL);
    close(p->client.fd);
    close(p->backend.fd);
    p->next_dead = dead;
    dead = p;
}

void lb_relay_reap(void)
{
    while (dead != NULL) {
        struct lb_pair *p = dead;
        dead = p->next_dead;
        free(p);
    }
}

/* MSG_NOSIGNAL: EPIPE instead of SIGPIPE */
static int flush(struct buf *b, int fd)
{
    while (b->off < b->len) {
        ssize_t n = send(fd, b->data + b->off, b->len - b->off, MSG_NOSIGNAL);
        if (n == -1) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return 0;
            return -1;
        }
        b->off += (size_t)n;
    }
    b->off = b->len = 0;
    return 0;
}

/* from -> to, then pass the EOF on */
static int pump(struct lb_endpoint *from, struct lb_endpoint *to)
{
    struct buf *b = buf_from(from);
    if (flush(b, to->fd) == -1)
        return -1;
    if (from->eof && b->len == 0 && !to->shut_wr) {
        if (shutdown(to->fd, SHUT_WR) == -1)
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
    return 0;
}

static int update_interest(struct lb_endpoint *e)
{
    uint32_t want = wanted(e);
    if (want == e->events)
        return 0;
    struct epoll_event ev = { .events = want, .data.ptr = e };
    if (epoll_ctl(e->pair->ep, EPOLL_CTL_MOD, e->fd, &ev) == -1)
        return -1;
    e->events = want;
    return 0;
}

void lb_relay_on_event(struct lb_endpoint *e, uint32_t events)
{
    struct lb_pair *p = e->pair;
    if (p->closed)
        return;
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

/* blocking for now, non-blocking in D6 */
static int connect_backend(const struct sockaddr_in *backend)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd == -1)
        return -1;
    if (connect(fd, (const struct sockaddr *)backend, sizeof *backend) == -1
        || lb_set_nonblock(fd) == -1) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

static int add(struct lb_endpoint *e)
{
    e->events = wanted(e);
    struct epoll_event ev = { .events = e->events, .data.ptr = e };
    return epoll_ctl(e->pair->ep, EPOLL_CTL_ADD, e->fd, &ev);
}

struct lb_pair *lb_pair_open(int ep, int cfd, const struct sockaddr_in *backend)
{
    int bfd = connect_backend(backend);
    if (bfd == -1) {
        perror("connect backend");
        close(cfd);
        return NULL;
    }
    struct lb_pair *p = calloc(1, sizeof *p);
    if (p == NULL) {
        close(cfd);
        close(bfd);
        return NULL;
    }
    p->ep = ep;
    p->client.pair = p;
    p->client.fd = cfd;
    p->backend.pair = p;
    p->backend.fd = bfd;

    if (add(&p->client) == -1) {
        perror("epoll_ctl ADD client");
        close(cfd);
        close(bfd);
        free(p);
        return NULL;
    }
    if (add(&p->backend) == -1) {
        perror("epoll_ctl ADD backend");
        pair_close(p);
        return NULL;
    }
    return p;
}
