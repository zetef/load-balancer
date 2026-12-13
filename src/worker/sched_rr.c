/* Round-robin: cursor over all slots, skips the ones not usable. */
#include "lb_sched.h"

#include <stdlib.h>

struct rr_state {
    unsigned next;
};

static int rr_init(void **state)
{
    *state = calloc(1, sizeof(struct rr_state));
    return *state == NULL ? -1 : 0;
}

static void rr_destroy(void *state)
{
    free(state);
}

static int rr_pick(void *state, const struct lb_table *t,
                   const struct sockaddr_in *client, uint64_t exclude)
{
    (void)client;
    struct rr_state *s = state;
    /* at most one full turn, so all DOWN gives -1 */
    for (unsigned k = 0; k < LB_MAX_BACKENDS; k++) {
        unsigned i = (s->next + k) % LB_MAX_BACKENDS;
        if ((exclude >> i) & 1)
            continue;
        if (lb_table_usable(t, (int)i)) {
            s->next = (i + 1) % LB_MAX_BACKENDS;
            return (int)i;
        }
    }
    return -1;
}

const struct lb_sched_ops lb_sched_rr = {
    .name    = "rr",
    .init    = rr_init,
    .destroy = rr_destroy,
    .pick    = rr_pick,
};
