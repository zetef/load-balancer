#ifndef LB_HEALTH_H
#define LB_HEALTH_H

#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>

#include "config.h"
#include "jobq.h"
#include "lb_shm.h"

/* K fix; o runda cu toate check-urile in timeout: ceil(N / K) * timeout_ms < interval_ms */
#define LB_HC_THREADS 4

/* copie privata a masterului pentru fiecare slot, sub table_mutex */
struct lb_hc_slot {
    int                in_use;
    char               name[LB_NAME_LEN];
    struct sockaddr_in addr;
    uint32_t           epoch;     /* creste cand reload-ul schimba slotul */
    int                pending;   /* un job in coada sau in lucru */
};

struct lb_hc {
    struct lb_shm    *shm;
    /* ordine: table_mutex, apoi mutexul cozii sau lock-ul din shm */
    pthread_mutex_t   table_mutex;
    struct lb_hc_slot slot[LB_MAX_BACKENDS];
    long              interval_ms;
    long              timeout_ms;
    int               rise;
    int               fall;
    int               verbose;

    struct lb_jobq    q;
    pthread_t         tid[LB_HC_THREADS];
    int               n_threads;
    _Atomic int       stopping;

    /* statistici, sub table_mutex */
    unsigned long     checks;
    unsigned long     stale;
    unsigned long     skipped;
};

/* connect neblocant + poll; 0 = conectat, -1 cu errno (ETIMEDOUT la timeout) */
int hc_check(const struct sockaddr_in *a, int timeout_ms);

/* dupa blocarea semnalelor (C4): threadurile mostenesc masca */
int lb_hc_start(struct lb_hc *hc, struct lb_shm *shm, const struct lb_config *cfg, int verbose);

void lb_hc_lock(struct lb_hc *hc);
void lb_hc_unlock(struct lb_hc *hc);

/* cu table_mutex tinut, dupa un reload aplicat; 1 = s-a schimbat interval_ms */
int lb_hc_sync(struct lb_hc *hc, const struct lb_config *cfg);

/* producatorul, din bucla masterului: nu blocheaza niciodata; intoarce joburile puse */
int lb_hc_tick(struct lb_hc *hc);

/* opreste coada si face join pe toate threadurile */
void lb_hc_stop(struct lb_hc *hc);

#endif
