#ifndef LB_WORKER_H
#define LB_WORKER_H

#include "lb_sched.h"
#include "table.h"
#include "timer.h"

#define LB_CONNECT_TRIES 3
#define LB_DRAIN_MS      5000

/* State of one worker process. */
struct lb_worker {
    int                        idx;
    struct lb_table            table;
    const struct lb_sched_ops *ops;
    void                      *sched;
    long                       connect_ms;
    int                        sfd;     /* signalfd for SIGTERM/SIGINT */
    int                        tfd;     /* one timerfd for all the pairs */
    int64_t                    armed;   /* when tfd fires, 0 = not armed */
    int64_t                    now;     /* read once per loop turn */
    struct lb_timerq           idleq;
};

/* Re-reads the table and switches scheduler if the algorithm changed. */
int lb_worker_refresh(struct lb_worker *w);

#endif
