#ifndef LB_STATS_H
#define LB_STATS_H

#include <stdint.h>

#include "lb_shm.h"

#define LB_STATS_INTERVAL_MS 1000

/* ultima citire a contoarelor unui slot si ratele fata de cea dinainte */
struct lb_stats_slot {
    int      in_use;
    char     name[LB_NAME_LEN];
    int64_t  t_ms;
    uint64_t total;
    uint64_t bytes_in;
    uint64_t bytes_out;
    double   cps;
    double   in_bps;        /* octeti pe secunda */
    double   out_bps;
};

/* privat masterului, un singur thread */
struct lb_stats {
    int64_t              start_ms;
    struct lb_stats_slot slot[LB_MAX_BACKENDS];
};

void lb_stats_init(struct lb_stats *st, const struct lb_shm *shm, int64_t now_ms);

/* Dupa un reload: sloturile cu alt backend pornesc de la rata 0. */
void lb_stats_sync(struct lb_stats *st, const struct lb_shm *shm, int64_t now_ms);

/* Un tick: rate = diferenta de contor / timpul real trecut (CLOCK_MONOTONIC). */
void lb_stats_sample(struct lb_stats *st, const struct lb_shm *shm, int64_t now_ms);

#endif
