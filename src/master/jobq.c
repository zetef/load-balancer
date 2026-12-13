/* Coada marginita de joburi (C5): producator-consumator */
#include <errno.h>

#include "jobq.h"

int jobq_init(struct lb_jobq *q, int cap)
{
    if (cap < 1 || cap > LB_JOBQ_CAP) {
        return EINVAL;
    }
    q->cap = cap;
    q->head = q->tail = q->count = 0;
    q->stopping = 0;

    int rc = pthread_mutex_init(&q->m, NULL);
    if (rc != 0) {
        return rc;
    }
    rc = pthread_cond_init(&q->not_empty, NULL);
    if (rc != 0) {
        pthread_mutex_destroy(&q->m);
        return rc;
    }
    rc = pthread_cond_init(&q->not_full, NULL);
    if (rc != 0) {
        pthread_cond_destroy(&q->not_empty);
        pthread_mutex_destroy(&q->m);
        return rc;
    }
    return 0;
}

void jobq_destroy(struct lb_jobq *q)
{
    pthread_cond_destroy(&q->not_full);
    pthread_cond_destroy(&q->not_empty);
    pthread_mutex_destroy(&q->m);
}

/* apelat cu q->m tinut si count < cap */
static void put(struct lb_jobq *q, const struct lb_job *job)
{
    q->buf[q->tail] = *job;
    q->tail = (q->tail + 1) % q->cap;
    q->count++;
    pthread_cond_signal(&q->not_empty);
}

int jobq_push(struct lb_jobq *q, const struct lb_job *job)
{
    pthread_mutex_lock(&q->m);
    /* while, nu if: trezire falsa sau loc furat de alt producator */
    while (q->count == q->cap && !q->stopping) {
        pthread_cond_wait(&q->not_full, &q->m);
    }
    if (q->stopping) {
        pthread_mutex_unlock(&q->m);
        return -1;
    }
    put(q, job);
    pthread_mutex_unlock(&q->m);
    return 0;
}

int jobq_try_push(struct lb_jobq *q, const struct lb_job *job)
{
    int rc = 0;
    pthread_mutex_lock(&q->m);
    if (q->stopping) {
        rc = -1;
    } else if (q->count == q->cap) {
        rc = 1;
    } else {
        put(q, job);
    }
    pthread_mutex_unlock(&q->m);
    return rc;
}

int jobq_pop(struct lb_jobq *q, struct lb_job *out)
{
    pthread_mutex_lock(&q->m);
    while (q->count == 0 && !q->stopping) {
        pthread_cond_wait(&q->not_empty, &q->m);
    }
    if (q->count == 0) {
        pthread_mutex_unlock(&q->m);
        return -1;
    }
    *out = q->buf[q->head];
    q->head = (q->head + 1) % q->cap;
    q->count--;
    pthread_cond_signal(&q->not_full);
    pthread_mutex_unlock(&q->m);
    return 0;
}

void jobq_stop(struct lb_jobq *q)
{
    pthread_mutex_lock(&q->m);
    q->stopping = 1;
    /* broadcast: fiecare thread care asteapta trebuie sa vada stopping */
    pthread_cond_broadcast(&q->not_empty);
    pthread_cond_broadcast(&q->not_full);
    pthread_mutex_unlock(&q->m);
}
