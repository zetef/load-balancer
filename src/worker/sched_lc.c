/* Least-connections: smallest active_conns among usable backends.
 * Ties rotate, else sequential clients would all hit the lowest index. */
#include "lb_sched.h"

#include <stdlib.h>

struct lc_state {
    unsigned start;
};

static int lc_init(void **state)
{
    *state = calloc(1, sizeof(struct lc_state));
    return *state == NULL ? -1 : 0;
}

static void lc_destroy(void *state)
{
    free(state);
}

static int lc_pick(void *state, const struct lb_table *t,
                   const struct sockaddr_in *client, uint64_t exclude)
{
    (void)client;
    struct lc_state *s = state;
    int best = -1;
    uint32_t best_n = 0;
    for (unsigned k = 0; k < LB_MAX_BACKENDS; k++) {
        unsigned i = (s->start + k) % LB_MAX_BACKENDS;
        if (((exclude >> i) & 1) || !lb_table_usable(t, (int)i))
            continue;
        uint32_t n = atomic_load_explicit(&t->shm->backends[i].active_conns,
                                          memory_order_relaxed);
        if (best == -1 || n < best_n) {
            best = (int)i;
            best_n = n;
        }
    }
    if (best != -1)
        s->start = ((unsigned)best + 1) % LB_MAX_BACKENDS;
    return best;
}

const struct lb_sched_ops lb_sched_lc = {
    .name    = "leastconn",
    .init    = lc_init,
    .destroy = lc_destroy,
    .pick    = lc_pick,
};
