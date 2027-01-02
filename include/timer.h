#ifndef LB_TIMER_H
#define LB_TIMER_H

#include <stdint.h>

/* Deadlines with the same duration. New ones go to the tail, so the list is
 * always sorted and the head expires first: O(1), no heap. */
struct lb_timerq;

struct lb_timer {
    int64_t           at;       /* ms, CLOCK_MONOTONIC */
    void             *owner;
    struct lb_timerq *q;        /* NULL = stopped */
    struct lb_timer  *prev, *next;
};

struct lb_timerq {
    long             ms;
    struct lb_timer *head, *tail;
};

/* Starts t, or pushes its deadline if it already runs. */
void lb_timer_start(struct lb_timerq *q, struct lb_timer *t, int64_t now);
void lb_timer_stop(struct lb_timer *t);

/* First timer past its deadline, or NULL. Stays in the queue. */
struct lb_timer *lb_timer_expired(const struct lb_timerq *q, int64_t now);

#endif
