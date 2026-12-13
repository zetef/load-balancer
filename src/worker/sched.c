#include "lb_sched.h"

#include <stddef.h>
#include <string.h>

static const struct lb_sched_ops *const registry[] = {
    &lb_sched_rr,
    &lb_sched_lc,
    &lb_sched_hash,
};

#define N_SCHED (sizeof registry / sizeof registry[0])

const struct lb_sched_ops *lb_sched_find(const char *name)
{
    for (size_t i = 0; i < N_SCHED; i++)
        if (strcmp(registry[i]->name, name) == 0)
            return registry[i];
    return NULL;
}

const struct lb_sched_ops *lb_sched_for_algo(int algo)
{
    switch (algo) {
    case LB_ALGO_RR:        return lb_sched_find("rr");
    case LB_ALGO_LEASTCONN: return lb_sched_find("leastconn");
    case LB_ALGO_IPHASH:    return lb_sched_find("iphash");
    default:                return NULL;
    }
}
