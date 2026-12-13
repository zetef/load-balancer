#ifndef LB_WORKER_H
#define LB_WORKER_H

#include "lb_sched.h"
#include "table.h"

#define LB_CONNECT_TRIES 3
#define LB_DRAIN_MS      5000

/* State of one worker process. */
struct lb_worker {
    int                        idx;
    struct lb_table            table;
    const struct lb_sched_ops *ops;
    void                      *sched;
    long                       connect_ms;
    long                       idle_ms;
    int                        sfd;     /* signalfd for SIGTERM/SIGINT */
};

/* Re-reads the table and switches scheduler if the algorithm changed. */
int lb_worker_refresh(struct lb_worker *w);

#endif
