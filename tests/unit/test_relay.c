/* Connect, retry and timeouts of the relay on loopback sockets. The clock is
 * w.now, so the test moves it by hand instead of sleeping. */
#include <arpa/inet.h>
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "lb_sched.h"
#include "relay.h"
#include "worker.h"

#define CONNECT_MS 500
#define IDLE_MS    2000

static struct lb_worker w;
static int ep;

static int count_fds(void)
{
    DIR *d = opendir("/proc/self/fd");
    assert(d != NULL);
    int n = 0;
    while (readdir(d) != NULL)
        n++;
    closedir(d);
    return n;
}

static void setup(void)
{
    memset(&w, 0, sizeof w);
    w.table.shm = calloc(1, sizeof *w.table.shm);
    assert(w.table.shm != NULL);
    w.ops = &lb_sched_rr;
    assert(w.ops->init(&w.sched) == 0);
    w.connectq.ms = CONNECT_MS;
    w.idleq.ms = IDLE_MS;
    w.now = 1000;
    ep = epoll_create1(EPOLL_CLOEXEC);
    assert(ep >= 0);
}

static void teardown(void)
{
    assert(lb_relay_live() == 0);
    assert(lb_relay_next_deadline(&w) == -1);
    assert(atomic_load(&w.table.shm->workers[0].active_conns) == 0);
    for (int i = 0; i < LB_MAX_BACKENDS; i++)
        assert(atomic_load(&w.table.shm->backends[i].active_conns) == 0);
    w.ops->destroy(w.sched);
    free(w.table.shm);
    close(ep);
}

/* backlog -1: bound but not listening, so connects are refused */
static int add_backend(int i, int backlog)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(fd >= 0);
    struct sockaddr_in *a = &w.table.addr[i];
    a->sin_family = AF_INET;
    a->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof *a;
    assert(bind(fd, (struct sockaddr *)a, len) == 0);
    assert(getsockname(fd, (struct sockaddr *)a, &len) == 0);
    if (backlog >= 0)
        assert(listen(fd, backlog) == 0);
    w.table.in_use[i] = 1;
    snprintf(w.table.name[i], sizeof w.table.name[i], "web%d", i + 1);
    atomic_store(&w.table.shm->backends[i].health_state, LB_HEALTH_UP);
    atomic_store(&w.table.shm->backends[i].admin_state, LB_ADMIN_ENABLED);
    return fd;
}

/* fills the accept queue of a backend with backlog 0: the kernel drops new SYNs */
static void fill_queue(int i, int *fds, int n)
{
    const struct sockaddr_in *a = &w.table.addr[i];
    for (int k = 0; k < n; k++) {
        fds[k] = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
        assert(fds[k] >= 0);
        int rc = connect(fds[k], (const struct sockaddr *)a, sizeof *a);
        assert(rc == 0 || errno == EINPROGRESS);
    }
}

static void close_all(const int *fds, int n)
{
    for (int i = 0; i < n; i++)
        close(fds[i]);
}

/* A real TCP connection (a socketpair reports HUP differently). Returns the
 * end of the client. */
static int open_client(void)
{
    struct sockaddr_in a = { .sin_family = AF_INET };
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof a;
    int l = socket(AF_INET, SOCK_STREAM, 0), c = socket(AF_INET, SOCK_STREAM, 0);
    assert(l >= 0 && c >= 0);
    assert(bind(l, (struct sockaddr *)&a, len) == 0 && listen(l, 1) == 0);
    assert(getsockname(l, (struct sockaddr *)&a, &len) == 0);
    assert(connect(c, (struct sockaddr *)&a, len) == 0);
    int s = accept4(l, (struct sockaddr *)&a, &len, SOCK_NONBLOCK);
    assert(s >= 0);
    close(l);
    assert(fcntl(c, F_SETFL, O_NONBLOCK) == 0);
    lb_pair_open(ep, s, &w, &a);
    return c;
}

/* close with RST instead of FIN */
static void reset(int fd)
{
    struct linger lg = { .l_onoff = 1, .l_linger = 0 };
    assert(setsockopt(fd, SOL_SOCKET, SO_LINGER, &lg, sizeof lg) == 0);
    close(fd);
}

/* loop turns until nothing happens; an event that never stops is a bug */
static void run(void)
{
    struct epoll_event evs[16];
    int n, turns = 0;
    while ((n = epoll_wait(ep, evs, 16, 50)) > 0) {
        for (int i = 0; i < n; i++)
            lb_relay_on_event(evs[i].data.ptr, evs[i].events);
        lb_relay_reap();
        assert(++turns < 100);
    }
    assert(n == 0);
}

static void advance(long ms)
{
    w.now += ms;
    lb_relay_expire(&w);
    lb_relay_reap();
}

static unsigned long fails(int i)
{
    return atomic_load(&w.table.shm->backends[i].passive_failures);
}

static unsigned long total(int i)
{
    return atomic_load(&w.table.shm->backends[i].total_conns);
}

static int got_eof(int fd)
{
    char c;
    return read(fd, &c, 1) == 0;
}

/* web1 fails in some way, the client must end up talking to web2 */
static void check_on_web2(int cfd, int lfd)
{
    char buf[8];
    int s = accept(lfd, NULL, NULL);
    assert(s >= 0);
    assert(fails(0) == 1 && total(0) == 0);
    assert(fails(1) == 0 && total(1) == 1);
    assert(write(cfd, "ping", 4) == 4);
    run();
    assert(read(s, buf, sizeof buf) == 4 && memcmp(buf, "ping", 4) == 0);
    assert(write(s, "pong", 4) == 4);
    close(s);
    run();
    assert(read(cfd, buf, sizeof buf) == 4 && memcmp(buf, "pong", 4) == 0);
    assert(got_eof(cfd));
    close(cfd);
    run();
}

static void test_refused(void)
{
    setup();
    int b1 = add_backend(0, -1), b2 = add_backend(1, 8);
    int c = open_client();
    run();
    check_on_web2(c, b2);
    close(b1);
    close(b2);
    teardown();
    printf("ok   refused connect moves to the next backend\n");
}

static void test_connect_timeout(void)
{
    setup();
    int b1 = add_backend(0, 0), b2 = add_backend(1, 8);
    int full[4];
    fill_queue(0, full, 4);
    int c = open_client();
    run();
    advance(CONNECT_MS - 1);
    assert(fails(0) == 0);
    advance(1);
    run();
    check_on_web2(c, b2);
    close_all(full, 4);
    close(b1);
    close(b2);
    teardown();
    printf("ok   connect timeout moves to the next backend\n");
}

static void test_all_dead(void)
{
    setup();
    int b[4];
    for (int i = 0; i < 4; i++)
        b[i] = add_backend(i, -1);
    int c = open_client();
    run();
    assert(got_eof(c));
    assert(fails(0) + fails(1) + fails(2) + fails(3) == LB_CONNECT_TRIES);
    close(c);
    close_all(b, 4);
    teardown();
    printf("ok   all dead: client closed after %d tries\n", LB_CONNECT_TRIES);
}

static void test_client_reset(void)
{
    setup();
    int b1 = add_backend(0, 0), full[4];
    fill_queue(0, full, 4);
    int c = open_client();
    run();
    assert(lb_relay_live() == 1);
    reset(c);
    run();
    assert(lb_relay_live() == 0);
    assert(fails(0) == 0 && total(0) == 0);
    close_all(full, 4);
    close(b1);
    teardown();
    printf("ok   client reset during the connect, backend not blamed\n");
}

/* a FIN is only half of the connection: the backend still gets the request */
static void test_client_fin(void)
{
    setup();
    int b1 = add_backend(0, 8);
    char buf[8];
    int c = open_client();
    assert(write(c, "ping", 4) == 4);
    assert(shutdown(c, SHUT_WR) == 0);
    run();
    int s = accept(b1, NULL, NULL);
    assert(s >= 0);
    assert(read(s, buf, sizeof buf) == 4 && got_eof(s));
    assert(write(s, "pong", 4) == 4);
    close(s);
    run();
    assert(read(c, buf, sizeof buf) == 4 && got_eof(c));
    close(c);
    close(b1);
    teardown();
    printf("ok   request and FIN sent before the backend was connected\n");
}

/* the pair closes while the client still has most of the answer to read */
static void test_slow_client(void)
{
    enum { TOTAL = 512 * 1024, STEP = 32 * 1024 };
    static char out[TOTAL], in[TOTAL];
    for (int i = 0; i < TOTAL; i++)
        out[i] = (char)(i % 251);
    setup();
    int b1 = add_backend(0, 8);
    int c = open_client();
    assert(shutdown(c, SHUT_WR) == 0);
    run();
    int s = accept4(b1, NULL, NULL, SOCK_NONBLOCK);
    assert(s >= 0 && got_eof(s));

    int sent = 0, got = 0, unread = 0;
    while (got < TOTAL) {
        if (sent < TOTAL) {
            ssize_t n = send(s, out + sent, TOTAL - sent, MSG_NOSIGNAL);
            assert(n > 0 || errno == EAGAIN);
            if (n > 0 && (sent += (int)n) == TOTAL)
                close(s);
        }
        run();
        if (lb_relay_live() == 0 && unread == 0)
            unread = TOTAL - got;
        int want = TOTAL - got < STEP ? TOTAL - got : STEP;
        ssize_t n = read(c, in + got, want);
        assert(n > 0);
        got += (int)n;
    }
    assert(unread > STEP);
    assert(got_eof(c) && memcmp(in, out, TOTAL) == 0);
    close(c);
    close(b1);
    teardown();
    printf("ok   slow client gets the whole answer, %d bytes after the close\n", unread);
}

static void test_idle(void)
{
    setup();
    int b1 = add_backend(0, 8);

    /* the backend owes an answer: its fault */
    int c = open_client();
    run();
    w.now += IDLE_MS - 1;
    assert(write(c, "ping", 4) == 4);
    run();
    advance(IDLE_MS - 1);       /* the write pushed the deadline back */
    assert(lb_relay_live() == 1);
    advance(1);
    assert(got_eof(c) && fails(0) == 1);
    close(c);

    /* the client never said anything: nobody's fault */
    c = open_client();
    run();
    advance(IDLE_MS);
    assert(got_eof(c) && fails(0) == 1);
    close(c);
    close(b1);
    teardown();
    printf("ok   idle timeout, counted only when the backend owes an answer\n");
}

static void test_disable(void)
{
    setup();
    int b1 = add_backend(0, 8), b2 = add_backend(1, 8);
    int c1 = open_client(), c2 = open_client();
    run();
    advance(0);
    assert(lb_relay_live() == 2);
    assert(lb_relay_next_deadline(&w) == w.now + LB_ADMIN_MS);

    atomic_store(&w.table.shm->backends[1].admin_state, LB_ADMIN_DRAIN);
    advance(LB_ADMIN_MS);
    assert(lb_relay_live() == 2);

    atomic_store(&w.table.shm->backends[0].admin_state, LB_ADMIN_DISABLED);
    advance(LB_ADMIN_MS);
    assert(lb_relay_live() == 1 && got_eof(c1) && !got_eof(c2));
    assert(fails(0) == 0);
    close(c1);
    reset(c2);
    run();
    close(b1);
    close(b2);
    teardown();
    printf("ok   disable cuts the open pairs, drain does not\n");
}

/* disabled while connecting: the client moves to web2, nobody is blamed */
static void test_disable_connecting(void)
{
    setup();
    int b1 = add_backend(0, 0), b2 = add_backend(1, 8), full[4];
    fill_queue(0, full, 4);
    int c = open_client();
    run();
    atomic_store(&w.table.shm->backends[0].admin_state, LB_ADMIN_DISABLED);
    advance(0);
    run();
    assert(lb_relay_live() == 1 && fails(0) == 0 && total(1) == 1);
    reset(c);
    run();
    close_all(full, 4);
    close(b1);
    close(b2);
    teardown();
    printf("ok   disable during the connect moves the client\n");
}

int main(void)
{
    int before = count_fds();
    test_refused();
    test_connect_timeout();
    test_all_dead();
    test_client_reset();
    test_client_fin();
    test_slow_client();
    test_idle();
    test_disable();
    test_disable_connecting();
    assert(count_fds() == before);
    printf("ok   no fd left open\n");
    return 0;
}
