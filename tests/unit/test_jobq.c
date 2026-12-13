/* Test de stres pentru coada marginita (C5 pasul 1) */
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "jobq.h"

#define PRODUCERS 4
#define CONSUMERS 4
#define TOTAL     100000
#define PER_PROD  (TOTAL / PRODUCERS)

static struct lb_jobq q;
static _Atomic unsigned char seen[TOTAL];
static _Atomic long long sum;
static _Atomic int consumed;

static void *producer(void *arg)
{
    int base = *(int *)arg * PER_PROD;
    for (int i = 0; i < PER_PROD; i++) {
        struct lb_job j;
        memset(&j, 0, sizeof j);
        j.slot = base + i;
        assert(jobq_push(&q, &j) == 0);
    }
    return NULL;
}

static void *consumer(void *arg)
{
    (void)arg;
    struct lb_job j;
    while (jobq_pop(&q, &j) == 0) {
        assert(j.slot >= 0 && j.slot < TOTAL);
        atomic_fetch_add(&seen[j.slot], 1);
        atomic_fetch_add(&sum, j.slot);
        atomic_fetch_add(&consumed, 1);
    }
    return NULL;
}

int main(void)
{
    /* coada mica: producatorii chiar ajung sa astepte pe not_full */
    assert(jobq_init(&q, 8) == 0);

    pthread_t p[PRODUCERS], c[CONSUMERS];
    int ids[PRODUCERS];
    for (int i = 0; i < CONSUMERS; i++) {
        assert(pthread_create(&c[i], NULL, consumer, NULL) == 0);
    }
    for (int i = 0; i < PRODUCERS; i++) {
        ids[i] = i;
        assert(pthread_create(&p[i], NULL, producer, &ids[i]) == 0);
    }
    for (int i = 0; i < PRODUCERS; i++) {
        pthread_join(p[i], NULL);
    }
    /* pop goleste coada inainte sa raporteze oprirea */
    jobq_stop(&q);
    for (int i = 0; i < CONSUMERS; i++) {
        pthread_join(c[i], NULL);
    }

    assert(atomic_load(&consumed) == TOTAL);
    assert(atomic_load(&sum) == (long long)TOTAL * (TOTAL - 1) / 2);
    for (int i = 0; i < TOTAL; i++) {
        assert(atomic_load(&seen[i]) == 1);
    }

    struct lb_job j;
    memset(&j, 0, sizeof j);
    assert(jobq_push(&q, &j) == -1);
    assert(jobq_try_push(&q, &j) == -1);
    assert(jobq_pop(&q, &j) == -1);
    jobq_destroy(&q);

    struct lb_jobq small;
    assert(jobq_init(&small, 2) == 0);
    assert(jobq_try_push(&small, &j) == 0);
    assert(jobq_try_push(&small, &j) == 0);
    assert(jobq_try_push(&small, &j) == 1);
    jobq_destroy(&small);
    assert(jobq_init(&small, 0) != 0);
    assert(jobq_init(&small, LB_JOBQ_CAP + 1) != 0);

    printf("test_jobq: %d producers, %d consumers, %d jobs, each consumed once: ok\n",
           PRODUCERS, CONSUMERS, TOTAL);
    return 0;
}
