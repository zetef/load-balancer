/* Single-threaded epoll loop.
 *
 * Decision: level-triggered (LT). It forgives a handler that does not drain
 * the socket (epoll_wait reports the fd again), and the cost of the extra
 * wakeups is small next to the bug risk of edge-triggered; ET can be
 * measured in D8 if the benchmarks ask for it.
 *
 * epoll_data.ptr is &listener_tag, &signal_tag, &timer_tag, a struct lb_conn * (echo)
 * or a struct lb_endpoint * (relay).
 */
#include "lb_loop.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include "lb_conn.h"
#include "log.h"
#include "net.h"
#include "relay.h"
#include "worker.h"

#define MAX_EVENTS 64
#define ACCEPT_PAUSE_MS 100

static char listener_tag;   /* only its address matters */
static char signal_tag;
static char timer_tag;

static void close_conn(int ep, struct lb_conn *c)
{
    /* DEL first: harmless when close would remove it anyway, and correct if
     * the open file description is ever shared (dup, fork). */
    epoll_ctl(ep, EPOLL_CTL_DEL, lb_conn_fd(c), NULL);
    lb_conn_free(c);
}

/* Accept every pending connection (until EAGAIN or the limit) and register it. */
static void accept_all(int ep, int lfd, struct lb_worker *w)
{
    while (w == NULL || lb_relay_live() < w->max_pairs) {
        struct sockaddr_in client;
        socklen_t len = sizeof client;
        int cfd = accept4(lfd, (struct sockaddr *)&client, &len,
                          SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd == -1) {
            if (errno == EINTR || errno == ECONNABORTED)
                continue;               /* skip this one */
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                lb_log(LB_LOG_ERROR, "accept4: %s", strerror(errno));   /* ENFILE etc: keep serving */
                if (w != NULL)
                    w->accept_at = w->now + ACCEPT_PAUSE_MS;
            }
            return;
        }
        if (w != NULL) {
            lb_pair_open(ep, cfd, w, &client);
            continue;
        }
        struct lb_conn *c = lb_conn_new(cfd);
        if (c == NULL) {
            close(cfd);
            return;
        }
        struct epoll_event ev = { .events = lb_conn_events(c), .data.ptr = c };
        if (epoll_ctl(ep, EPOLL_CTL_ADD, cfd, &ev) == -1) {
            lb_log(LB_LOG_ERROR, "epoll_ctl ADD: %s", strerror(errno));
            lb_conn_free(c);
        }
    }
}

static void handle_conn(int ep, struct lb_conn *c)
{
    uint32_t before = lb_conn_events(c);
    /* Dispatch on the mode the conn is in, not on the event bits: EPOLLHUP
     * and EPOLLERR are always reported, and the handler's own syscall finds
     * the error (read/write returns 0 or -1) and asks for a close. */
    int want = (before & EPOLLOUT) ? lb_conn_on_writable(c)
                                   : lb_conn_on_readable(c);
    if (want == -1) {
        close_conn(ep, c);
        return;
    }
    if ((uint32_t)want != before) {
        struct epoll_event ev = { .events = (uint32_t)want, .data.ptr = c };
        if (epoll_ctl(ep, EPOLL_CTL_MOD, lb_conn_fd(c), &ev) == -1) {
            lb_log(LB_LOG_ERROR, "epoll_ctl MOD: %s", strerror(errno));
            close_conn(ep, c);
        }
    }
}

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* SIGTERM/SIGINT: stop accepting, let the open pairs finish. 1 = drain started
 * Read even while draining: unread, epoll would report it forever. */
static int on_signal(int ep, int lfd, struct lb_worker *w, int draining)
{
    struct signalfd_siginfo si;
    int start = 0;
    while (read(w->sfd, &si, sizeof si) == (ssize_t)sizeof si) {
        if (si.ssi_signo == SIGTERM || si.ssi_signo == SIGINT)
            start = 1;
        else
            lb_log(LB_LOG_INFO, "SIGHUP ignored, the reload comes through shm");
    }
    if (!start || draining)
        return 0;
    epoll_ctl(ep, EPOLL_CTL_DEL, lfd, NULL);
    close(lfd);
    lb_log(LB_LOG_INFO, "draining %d connections", lb_relay_live());
    return 1;
}

/* 8 bytes = number of expirations; unread, epoll would report it forever */
static void on_timer(struct lb_worker *w)
{
    uint64_t times;
    if (read(w->tfd, &times, sizeof times) == (ssize_t)sizeof times)
        w->armed = 0;
}

/* Level-triggered: a listener we can't accept from would wake us forever.
 * Paused, the clients wait in the kernel queue. */
static int update_listener(int ep, int lfd, struct lb_worker *w)
{
    int full = lb_relay_live() >= w->max_pairs;
    int pause = full || w->now < w->accept_at;
    if (pause == w->paused)
        return 0;
    struct epoll_event ev = { .events = pause ? 0 : EPOLLIN, .data.ptr = &listener_tag };
    if (epoll_ctl(ep, EPOLL_CTL_MOD, lfd, &ev) == -1)
        return -1;
    w->paused = pause;
    if (full && w->now >= w->warn_at) {
        lb_log(LB_LOG_WARN, "%d connections open, the fd limit: accept paused",
               lb_relay_live());
        w->warn_at = w->now + 1000;
    }
    return 0;
}

/* Only moves the timer earlier. If a deadline was pushed back in the
 * meantime we wake up once for nothing, but save a syscall per read. */
static int arm_timer(struct lb_worker *w)
{
    int64_t at = lb_relay_next_deadline(w);
    if (w->now < w->accept_at && (at == -1 || w->accept_at < at))
        at = w->accept_at;
    if (at == -1 || (w->armed != 0 && w->armed <= at))
        return 0;
    struct itimerspec its = {
        .it_value = { .tv_sec = at / 1000, .tv_nsec = (at % 1000) * 1000000 },
    };
    if (timerfd_settime(w->tfd, TFD_TIMER_ABSTIME, &its, NULL) == -1)
        return -1;
    w->armed = at;
    return 0;
}

int lb_loop_run(int lfd, struct lb_worker *w)
{
    if (lb_set_nonblock(lfd) == -1)
        return -1;
    int ep = epoll_create1(EPOLL_CLOEXEC);
    if (ep == -1)
        return -1;
    struct epoll_event lev = { .events = EPOLLIN, .data.ptr = &listener_tag };
    struct epoll_event sev = { .events = EPOLLIN, .data.ptr = &signal_tag };
    struct epoll_event tev = { .events = EPOLLIN, .data.ptr = &timer_tag };
    if (epoll_ctl(ep, EPOLL_CTL_ADD, lfd, &lev) == -1
        || (w != NULL && epoll_ctl(ep, EPOLL_CTL_ADD, w->sfd, &sev) == -1)
        || (w != NULL && epoll_ctl(ep, EPOLL_CTL_ADD, w->tfd, &tev) == -1)) {
        int saved = errno;
        close(ep);
        errno = saved;
        return -1;
    }

    struct epoll_event evs[MAX_EVENTS];
    int64_t drain_end = -1;
    for (;;) {
        int timeout = -1;
        if (drain_end >= 0) {
            if (lb_relay_live() == 0 || now_ms() >= drain_end)
                break;
            timeout = (int)(drain_end - now_ms());
        }
        int n = epoll_wait(ep, evs, MAX_EVENTS, timeout);
        if (n == -1) {
            if (errno == EINTR)
                continue;
            int saved = errno;
            close(ep);
            errno = saved;
            return -1;
        }
        if (w != NULL)
            w->now = now_ms();
        for (int i = 0; i < n; i++) {
            if (evs[i].data.ptr == &listener_tag) {
                if (drain_end < 0)
                    accept_all(ep, lfd, w);
            } else if (evs[i].data.ptr == &signal_tag) {
                if (on_signal(ep, lfd, w, drain_end >= 0))
                    drain_end = now_ms() + LB_DRAIN_MS;
            } else if (evs[i].data.ptr == &timer_tag) {
                on_timer(w);
            } else if (w != NULL) {
                lb_relay_on_event(evs[i].data.ptr, evs[i].events);
            } else {
                handle_conn(ep, evs[i].data.ptr);
            }
        }
        if (w != NULL) {
            lb_relay_expire(w);
            if (drain_end < 0 && update_listener(ep, lfd, w) == -1)
                lb_log(LB_LOG_ERROR, "epoll_ctl MOD: %s", strerror(errno));
            if (arm_timer(w) == -1)
                lb_log(LB_LOG_ERROR, "timerfd_settime: %s", strerror(errno));
        }
        lb_relay_reap();
    }
    if (lb_relay_live() > 0)
        lb_log(LB_LOG_WARN, "drain deadline, closing %d connections", lb_relay_live());
    lb_relay_close_all();
    lb_relay_reap();
    close(ep);
    return 0;
}
