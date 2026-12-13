#include "worker.h"

#include <stdio.h>

int lb_worker_refresh(struct lb_worker *w)
{
    int rc = lb_table_refresh(&w->table);
    if (rc != 1)
        return rc;
    const struct lb_sched_ops *ops = lb_sched_for_algo(w->table.algorithm);
    if (ops == NULL || ops == w->ops)
        return 0;
    void *st;
    if (ops->init(&st) == -1)
        return -1;
    if (w->ops != NULL)
        w->ops->destroy(w->sched);
    w->ops = ops;
    w->sched = st;
    fprintf(stderr, "lb_worker[%d]: generation %llu, scheduler %s\n", w->idx,
            (unsigned long long)w->table.generation, ops->name);
    return 0;
}
