#ifndef LB_SCHED_OPS_H
#define LB_SCHED_OPS_H

#include <stddef.h>
#include <stdint.h>
#include <netinet/in.h>

#include "table.h"

/* Scheduler interface. state is private to each implementation. */
struct lb_sched_ops {
    const char *name;
    int  (*init)(void **state);
    void (*destroy)(void *state);
    /* backend index, or -1 if no usable backend; bit i of exclude skips i */
    int  (*pick)(void *state, const struct lb_table *t,
                 const struct sockaddr_in *client, uint64_t exclude);
};

extern const struct lb_sched_ops lb_sched_rr;
extern const struct lb_sched_ops lb_sched_lc;
extern const struct lb_sched_ops lb_sched_hash;

uint32_t lb_fnv1a(const void *data, size_t len);

/* NULL if unknown */
const struct lb_sched_ops *lb_sched_find(const char *name);
const struct lb_sched_ops *lb_sched_for_algo(int algo);

#endif
