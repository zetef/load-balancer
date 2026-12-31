/* herd shared|exclusive|reuseport [conexiuni] (D7, pasul 3): 4 procese accepta pe acelasi port.
 *   shared     un fd de ascultare, mostenit prin fork
 *   exclusive  acelasi fd, inregistrat cu EPOLLEXCLUSIVE
 *   reuseport  fiecare proces cu socketul lui, SO_REUSEPORT
 * Scoate un rand de tabel; EAGAIN = proces trezit degeaba. */
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define PROCS 4
#define PORT  18081

struct counters {
    atomic_int ready;
    atomic_long ok[PROCS], again[PROCS];
};

static struct sockaddr_in addr = { .sin_family = AF_INET };

static void die(const char *what)
{
    perror(what);
    exit(1);
}

static int listener(int reuseport)
{
    int one = 1;
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd == -1)
        die("socket");
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) == -1)
        die("SO_REUSEADDR");
    if (reuseport && setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one) == -1)
        die("SO_REUSEPORT");
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) == -1)
        die("bind");
    if (listen(fd, 512) == -1)
        die("listen");
    return fd;
}

/* ruleaza pana la SIGTERM */
static void worker(int id, int lfd, uint32_t flags, struct counters *c)
{
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    int ep = epoll_create1(EPOLL_CLOEXEC);
    if (ep == -1)
        die("epoll_create1");
    struct epoll_event ev = { .events = EPOLLIN | flags };
    if (epoll_ctl(ep, EPOLL_CTL_ADD, lfd, &ev) == -1)
        die("epoll_ctl");
    atomic_fetch_add(&c->ready, 1);
    for (;;) {
        if (epoll_wait(ep, &ev, 1, -1) == -1) {
            if (errno == EINTR)
                continue;
            die("epoll_wait");
        }
        int fd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
        if (fd != -1) {
            atomic_fetch_add(&c->ok[id], 1);
            close(fd);
        } else if (errno == EAGAIN) {
            atomic_fetch_add(&c->again[id], 1);
        } else if (errno != ECONNABORTED && errno != EINTR) {
            die("accept4");
        }
    }
}

static long sum(atomic_long *v)
{
    long s = 0;
    for (int i = 0; i < PROCS; i++)
        s += atomic_load(&v[i]);
    return s;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "";
    int reuseport = strcmp(mode, "reuseport") == 0;
    int exclusive = strcmp(mode, "exclusive") == 0;
    long conns = argc > 2 ? atol(argv[2]) : 1000;
    if ((!reuseport && !exclusive && strcmp(mode, "shared") != 0) || conns < 1) {
        fprintf(stderr, "usage: %s shared|exclusive|reuseport [conexiuni]\n", argv[0]);
        return 2;
    }

    addr.sin_port = htons(PORT);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    struct counters *c = mmap(NULL, sizeof *c, PROT_READ | PROT_WRITE,
                              MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (c == MAP_FAILED)
        die("mmap");
    int lfd = reuseport ? -1 : listener(0);
    pid_t pid[PROCS];
    for (int i = 0; i < PROCS; i++) {
        pid[i] = fork();
        if (pid[i] == -1)
            die("fork");
        if (pid[i] == 0)
            worker(i, reuseport ? listener(1) : lfd, exclusive ? EPOLLEXCLUSIVE : 0, c);
    }
    for (int ms = 0; atomic_load(&c->ready) < PROCS; ms++) {
        if (ms == 2000) {
            fprintf(stderr, "procesele nu au pornit\n");
            return 1;
        }
        usleep(1000);
    }

    for (long i = 0; i < conns; i++) {
        int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd == -1)
            die("socket");
        if (connect(fd, (struct sockaddr *)&addr, sizeof addr) == -1)
            die("connect");
        close(fd);
        usleep(200);        /* sa apuce toti sa adoarma la loc in epoll_wait */
    }
    for (int ms = 0; sum(c->ok) < conns && ms < 2000; ms++)
        usleep(1000);
    usleep(10000);          /* ultimele treziri degeaba */

    for (int i = 0; i < PROCS; i++) {
        kill(pid[i], SIGTERM);
        waitpid(pid[i], NULL, 0);
    }
    printf("| %s | %ld | %ld | %.0f |", mode, sum(c->ok), sum(c->again),
           (double)sum(c->again) * 1000 / (double)conns);
    for (int i = 0; i < PROCS; i++)
        printf(" %ld", atomic_load(&c->ok[i]));
    printf(" |\n");
    return sum(c->ok) == conns ? 0 : 1;
}
