/* Teste pentru health checker (C5): hc_check, pool, rise/fall, admin, reload, stop.
 * Durata buclei de pool: HC_TEST_SECONDS (implicit 2; 60 pentru rularea lunga cu make tsan). */
#include <arpa/inet.h>
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "health.h"
#include "reload.h"
#include "shm.h"
#include "supervisor.h"

#define SLOW_IP "10.255.255.1"

static _Atomic int stop_accept;
static _Atomic int stop_toggle;

static int listener(struct sockaddr_in *out, int do_listen)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(fd != -1);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(fd, (struct sockaddr *)&a, sizeof a) == 0);
    if (do_listen) {
        assert(listen(fd, 128) == 0);
    }
    socklen_t len = sizeof *out;
    assert(getsockname(fd, (struct sockaddr *)out, &len) == 0);
    return fd;
}

/* accepta si inchide, ca backlog-ul sa nu se umple */
static void *acceptor(void *arg)
{
    int *fds = arg;
    while (!atomic_load(&stop_accept)) {
        struct pollfd p[2] = { { .fd = fds[0], .events = POLLIN }, { .fd = fds[1], .events = POLLIN } };
        int n = poll(p, fds[1] == -1 ? 1 : 2, 50);
        for (int i = 0; n > 0 && i < 2; i++) {
            if (p[i].revents & POLLIN) {
                int c = accept4(p[i].fd, NULL, NULL, SOCK_CLOEXEC);
                if (c != -1) {
                    close(c);
                }
            }
        }
    }
    return NULL;
}

static void *toggler(void *arg)
{
    struct lb_shm *shm = arg;
    while (!atomic_load(&stop_toggle)) {
        int a = atomic_load(&shm->backends[2].admin_state);
        atomic_store(&shm->backends[2].admin_state,
                     a == LB_ADMIN_ENABLED ? LB_ADMIN_DISABLED : LB_ADMIN_ENABLED);
        usleep(1000);
    }
    atomic_store(&shm->backends[2].admin_state, LB_ADMIN_ENABLED);
    return NULL;
}

static int count_fds(void)
{
    DIR *d = opendir("/proc/self/fd");
    assert(d != NULL);
    int n = 0;
    while (readdir(d) != NULL) {
        n++;
    }
    closedir(d);
    return n;
}

static void add_backend(struct lb_config *c, const char *name, const struct sockaddr_in *a)
{
    struct lb_config_backend *b = &c->backends[c->n_backends++];
    snprintf(b->name, sizeof b->name, "%s", name);
    b->addr = *a;
    b->weight = 1;
}

static void reload_to(struct lb_hc *hc, struct lb_shm *shm, const struct lb_config *c)
{
    struct lb_reload_plan p;
    char err[128];
    lb_hc_lock(hc);
    assert(lb_reload_plan(shm, c, &p, err, sizeof err) == 0);
    assert(lb_reload_apply(shm, &p) == 0);
    lb_hc_sync(hc, c);
    lb_hc_unlock(hc);
}

/* producatorul, ca bucla masterului: un tick pe interval, ms milisecunde */
static void run_ticks(struct lb_hc *hc, long ms)
{
    for (int64_t end = lb_now_ms() + ms; lb_now_ms() < end;) {
        lb_hc_tick(hc);
        usleep((useconds_t)hc->interval_ms * 1000);
    }
}

static int health(struct lb_shm *shm, int s)
{
    return atomic_load(&shm->backends[s].health_state);
}

static unsigned long stat_of(struct lb_hc *hc, unsigned long *field)
{
    lb_hc_lock(hc);
    unsigned long v = *field;
    lb_hc_unlock(hc);
    return v;
}

int main(void)
{
    const char *env = getenv("HC_TEST_SECONDS");
    long seconds = env != NULL ? atol(env) : 2;
    if (seconds < 1) {
        seconds = 1;
    }

    /* pasul 2: hc_check */
    struct sockaddr_in up1, up2, dead;
    int fds[2];
    fds[0] = listener(&up1, 1);
    fds[1] = listener(&up2, 1);
    int dead_fd = listener(&dead, 0);
    close(dead_fd);   /* portul nu mai asculta: RST la SYN */

    pthread_t acc;
    assert(pthread_create(&acc, NULL, acceptor, fds) == 0);

    assert(hc_check(&up1, 200) == 0);

    int64_t t0 = lb_now_ms();
    assert(hc_check(&dead, 200) == -1);
    int64_t refused_ms = lb_now_ms() - t0;
    assert(errno == ECONNREFUSED);
    assert(refused_ms < 100);

    struct sockaddr_in slow;
    assert(parse_ip_port(SLOW_IP ":80", &slow) == 0);
    t0 = lb_now_ms();
    assert(hc_check(&slow, 300) == -1);
    int saved = errno;
    int64_t slow_ms = lb_now_ms() - t0;
    assert(slow_ms <= 300 + 100);
    int slow_is_slow = slow_ms >= 290;
    printf("test_health: refused in %lld ms; %s:80 failed in %lld ms (%s)\n",
           (long long)refused_ms, SLOW_IP, (long long)slow_ms, strerror(saved));

    int before = count_fds();
    for (int i = 0; i < 1000; i++) {
        assert(hc_check(&up1, 200) == 0);
    }
    assert(count_fds() == before);
    printf("test_health: 1000 checks, fd count unchanged (%d)\n", before);

    /* pasii 3 si 4: pool, rise/fall, admin */
    struct lb_config cfg;
    memset(&cfg, 0, sizeof cfg);
    assert(parse_ip_port("127.0.0.1:8080", &cfg.listen) == 0);
    cfg.workers = 1;
    cfg.algorithm = LB_ALGO_RR;
    cfg.hc_interval_ms = 50;
    cfg.hc_timeout_ms = 40;
    cfg.hc_rise = 2;
    cfg.hc_fall = 3;
    add_backend(&cfg, "up1", &up1);
    add_backend(&cfg, "dead", &dead);
    add_backend(&cfg, "up2", &up2);

    char name[64];
    snprintf(name, sizeof name, "/lb_shm_test_health_%d", (int)getpid());
    struct lb_shm *shm = lb_shm_create(name, &cfg);
    assert(shm != NULL);

    static struct lb_hc hc;
    assert(lb_hc_start(&hc, shm, &cfg, 0) == 0);
    assert(hc.n_threads == LB_HC_THREADS);

    pthread_t tog;
    assert(pthread_create(&tog, NULL, toggler, shm) == 0);
    run_ticks(&hc, seconds * 1000);
    atomic_store(&stop_toggle, 1);
    pthread_join(tog, NULL);

    assert(health(shm, 0) == LB_HEALTH_UP);
    assert(health(shm, 1) == LB_HEALTH_DOWN);
    assert(health(shm, 2) == LB_HEALTH_UP);
    unsigned long checks = stat_of(&hc, &hc.checks);
    long rounds = seconds * 1000 / cfg.hc_interval_ms;
    assert(checks >= (unsigned long)(3 * rounds / 2));
    printf("test_health: %lu checks in %ld s, dead DOWN, up1/up2 UP\n", checks, seconds);

    /* DISABLED nu e atins de checker, nici la DOWN -> UP */
    atomic_store(&shm->backends[1].admin_state, LB_ADMIN_DISABLED);
    int revive_fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(revive_fd != -1);
    int one = 1;
    setsockopt(revive_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    assert(bind(revive_fd, (struct sockaddr *)&dead, sizeof dead) == 0);
    assert(listen(revive_fd, 128) == 0);
    run_ticks(&hc, 500);
    assert(health(shm, 1) == LB_HEALTH_UP);
    assert(atomic_load(&shm->backends[1].admin_state) == LB_ADMIN_DISABLED);
    close(revive_fd);
    run_ticks(&hc, 500);
    assert(health(shm, 1) == LB_HEALTH_DOWN);
    assert(atomic_load(&shm->backends[1].admin_state) == LB_ADMIN_DISABLED);
    printf("test_health: DISABLED kept through UP and DOWN\n");

    /* pasul 6: rezultat vechi dupa reload, aruncat */
    if (slow_is_slow) {
        struct lb_config cfg2 = cfg;
        assert(parse_ip_port(SLOW_IP ":80", &slow) == 0);
        add_backend(&cfg2, "slow", &slow);
        cfg2.hc_timeout_ms = 1000;
        cfg2.hc_interval_ms = 2000;
        reload_to(&hc, shm, &cfg2);
        lb_hc_tick(&hc);
        usleep(200 * 1000);
        reload_to(&hc, shm, &cfg);
        for (int i = 0; i < 30 && stat_of(&hc, &hc.stale) == 0; i++) {
            usleep(100 * 1000);
        }
        assert(stat_of(&hc, &hc.stale) >= 1);
        printf("test_health: stale result after reload discarded\n");
    } else {
        printf("test_health: %s fails fast on this network, stale test skipped\n", SLOW_IP);
    }

    /* oprire in timpul unui check lent: join in cel mult ~timeout_ms */
    struct lb_config cfg3 = cfg;
    if (slow_is_slow) {
        add_backend(&cfg3, "slow", &slow);
    }
    cfg3.hc_timeout_ms = 500;
    reload_to(&hc, shm, &cfg3);
    lb_hc_tick(&hc);
    usleep(50 * 1000);
    t0 = lb_now_ms();
    lb_hc_stop(&hc);
    int64_t stop_ms = lb_now_ms() - t0;
    assert(stop_ms <= 500 + 200);
    printf("test_health: pool stopped, %d threads joined in %lld ms\n",
           LB_HC_THREADS, (long long)stop_ms);

    atomic_store(&stop_accept, 1);
    pthread_join(acc, NULL);
    close(fds[0]);
    close(fds[1]);
    assert(lb_shm_destroy(shm, name) == 0);
    printf("test_health: ok\n");
    return 0;
}
