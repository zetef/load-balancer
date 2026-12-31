#include "timer.h"

#include <stddef.h>

void lb_timer_stop(struct lb_timer *t)
{
    struct lb_timerq *q = t->q;
    if (q == NULL)
        return;
    if (t->prev != NULL)
        t->prev->next = t->next;
    else
        q->head = t->next;
    if (t->next != NULL)
        t->next->prev = t->prev;
    else
        q->tail = t->prev;
    t->prev = t->next = NULL;
    t->q = NULL;
}

void lb_timer_start(struct lb_timerq *q, struct lb_timer *t, int64_t now)
{
    lb_timer_stop(t);
    t->at = now + q->ms;
    t->q = q;
    t->prev = q->tail;
    if (q->tail != NULL)
        q->tail->next = t;
    else
        q->head = t;
    q->tail = t;
}

struct lb_timer *lb_timer_expired(const struct lb_timerq *q, int64_t now)
{
    return q->head != NULL && q->head->at <= now ? q->head : NULL;
}
