/* Schedulers on a fake table: no region, a calloc'd struct lb_shm. */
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

int main(void)
{
    assert(lb_sched_find("nonsense") == NULL);
    printf("ok   unknown scheduler rejected\n");
    test_rr();
    printf("all sched tests passed\n");
    return 0;
}
