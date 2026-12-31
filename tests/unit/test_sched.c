/* Schedulers on a fake table: no region, a calloc'd struct lb_shm. */
#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lb_sched.h"

static struct lb_table *fake_table(int n)
{
    struct lb_table *t = calloc(1, sizeof *t);
    t->shm = calloc(1, sizeof *t->shm);
    assert(t != NULL && t->shm != NULL);
    for (int i = 0; i < n; i++) {
        t->in_use[i] = 1;
        atomic_store(&t->shm->backends[i].health_state, LB_HEALTH_UP);
        atomic_store(&t->shm->backends[i].admin_state, LB_ADMIN_ENABLED);
    }
    return t;
}

static void free_table(struct lb_table *t)
{
    free(t->shm);
    free(t);
}

static void set_health(struct lb_table *t, int i, int h)
{
    atomic_store(&t->shm->backends[i].health_state, h);
}

/* picks 30 times, counts per backend */
static void count(const struct lb_sched_ops *ops, void *st, struct lb_table *t,
                  int *hits, int n)
{
    memset(hits, 0, sizeof(int) * (size_t)n);
    for (int k = 0; k < 30; k++) {
        int i = ops->pick(st, t, NULL, 0);
        assert(i >= 0 && i < n);
        hits[i]++;
    }
}

static void test_rr(void)
{
    const struct lb_sched_ops *ops = lb_sched_find("rr");
    assert(ops == &lb_sched_rr);
    void *st;
    assert(ops->init(&st) == 0);
    struct lb_table *t = fake_table(3);
    int hits[3];

    count(ops, st, t, hits, 3);
    assert(hits[0] == 10 && hits[1] == 10 && hits[2] == 10);
    printf("ok   rr all UP 10/10/10\n");

    set_health(t, 1, LB_HEALTH_DOWN);
    count(ops, st, t, hits, 3);
    assert(hits[0] == 15 && hits[1] == 0 && hits[2] == 15);
    printf("ok   rr one DOWN 15/0/15\n");

    atomic_store(&t->shm->backends[2].admin_state, LB_ADMIN_DRAIN);
    assert(ops->pick(st, t, NULL, 0) == 0);
    assert(ops->pick(st, t, NULL, 1u << 0) == -1);
    printf("ok   rr skips DRAIN and excluded\n");

    for (int i = 0; i < 3; i++)
        set_health(t, i, LB_HEALTH_DOWN);
    assert(ops->pick(st, t, NULL, 0) == -1);
    printf("ok   rr all DOWN -> -1\n");

    ops->destroy(st);
    free_table(t);
}

static void test_lc(void)
{
    const struct lb_sched_ops *ops = lb_sched_find("leastconn");
    assert(ops == &lb_sched_lc);
    void *st;
    assert(ops->init(&st) == 0);
    struct lb_table *t = fake_table(3);
    int hits[3];

    count(ops, st, t, hits, 3);
    assert(hits[0] == 10 && hits[1] == 10 && hits[2] == 10);
    printf("ok   lc ties rotate 10/10/10\n");

    lb_backend_acquire(t, 0);
    lb_backend_acquire(t, 0);
    lb_backend_acquire(t, 2);
    assert(ops->pick(st, t, NULL, 0) == 1);
    lb_backend_acquire(t, 1);
    int p2 = ops->pick(st, t, NULL, 0);
    assert(p2 == 1 || p2 == 2);
    assert(ops->pick(st, t, NULL, 1u << 1 | 1u << 2) == 0);
    printf("ok   lc picks the fewest active_conns\n");

    lb_backend_release(t, 0);
    lb_backend_release(t, 0);
    lb_backend_release(t, 1);
    lb_backend_release(t, 2);
    for (int i = 0; i < 3; i++)
        assert(atomic_load(&t->shm->backends[i].active_conns) == 0);
    printf("ok   acquire/release pair back to 0\n");

    assert(atomic_load(&t->shm->backends[0].total_conns) == 0);
    lb_backend_connected(t, 0);
    assert(atomic_load(&t->shm->backends[0].total_conns) == 1);
    printf("ok   total counts only connects that worked\n");

    ops->destroy(st);
    free_table(t);
}

static struct sockaddr_in ip(const char *s)
{
    struct sockaddr_in a = { .sin_family = AF_INET };
    assert(inet_pton(AF_INET, s, &a.sin_addr) == 1);
    return a;
}

static void test_hash(void)
{
    const struct lb_sched_ops *ops = lb_sched_find("iphash");
    assert(ops == &lb_sched_hash);
    void *st;
    assert(ops->init(&st) == 0);
    struct lb_table *t = fake_table(3);

    /* reference values of FNV-1a 32 */
    assert(lb_fnv1a("", 0) == 0x811c9dc5u);
    assert(lb_fnv1a("a", 1) == 0xe40c292cu);

    struct sockaddr_in c = ip("10.0.0.7");
    int first = ops->pick(st, t, &c, 0);
    for (int k = 0; k < 20; k++) {
        c.sin_port = htons((uint16_t)(40000 + k));
        assert(ops->pick(st, t, &c, 0) == first);
    }
    printf("ok   iphash sticky per source address\n");

    int seen[3] = {0};
    char buf[32];
    for (int k = 1; k <= 60; k++) {
        snprintf(buf, sizeof buf, "10.0.1.%d", k);
        struct sockaddr_in a = ip(buf);
        seen[ops->pick(st, t, &a, 0)]++;
    }
    assert(seen[0] > 0 && seen[1] > 0 && seen[2] > 0);
    printf("ok   iphash spreads 60 sources %d/%d/%d\n", seen[0], seen[1], seen[2]);

    set_health(t, first, LB_HEALTH_DOWN);
    int moved = ops->pick(st, t, &c, 0);
    assert(moved != first && moved >= 0);
    printf("ok   iphash remaps when its backend is DOWN\n");

    ops->destroy(st);
    free_table(t);
}

int main(void)
{
    assert(lb_sched_find("nonsense") == NULL);
    printf("ok   unknown scheduler rejected\n");
    test_rr();
    test_lc();
    test_hash();
    printf("all sched tests passed\n");
    return 0;
}
