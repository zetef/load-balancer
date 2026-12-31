#ifndef LB_WORKER_H
#define LB_WORKER_H

#include "lb_sched.h"
#include "table.h"
#include "timer.h"

#define LB_CONNECT_TRIES 3
#define LB_DRAIN_MS      5000
#define LB_ADMIN_MS      500    /* how often open pairs look at admin_state */

/* State of one worker process. */
struct lb_worker {
    int                        idx;
    struct lb_table            table;
    const struct lb_sched_ops *ops;
    void                      *sched;
    int                        sfd;     /* signalfd for SIGTERM/SIGINT */
    int                        tfd;     /* one timerfd for all the pairs */
    int64_t                    armed;   /* when tfd fires, 0 = not armed */
    int64_t                    now;     /* read once per loop turn */
    int                        max_pairs;   /* from RLIMIT_NOFILE */
    int                        paused;      /* not accepting for now */
    int64_t                    accept_at;   /* no accept before this */
    int64_t                    warn_at;     /* one "fd limit" line per second */
    int64_t                    admin_at;    /* next look at admin_state */
    struct lb_timerq           connectq;
    struct lb_timerq           idleq;
};

/* Re-reads the table and switches scheduler if the algorithm changed. */
int lb_worker_refresh(struct lb_worker *w);

#endif
