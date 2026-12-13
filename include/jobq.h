#ifndef LB_JOBQ_H
#define LB_JOBQ_H

#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>

#define LB_JOBQ_CAP 64

/* totul copiat, fara pointeri in config: reload-ul poate schimba tabela */
struct lb_job {
    int                slot;
    uint32_t           epoch;
    struct sockaddr_in addr;
    int                timeout_ms;
};

/* buffer circular marginit: un mutex, doua variabile de conditie */
struct lb_jobq {
    pthread_mutex_t m;
    pthread_cond_t  not_empty;
    pthread_cond_t  not_full;
    struct lb_job   buf[LB_JOBQ_CAP];
    int             cap;
    int             head;
    int             tail;
    int             count;
    int             stopping;
};

/* 0 sau codul de eroare pthread; cap intre 1 si LB_JOBQ_CAP */
int jobq_init(struct lb_jobq *q, int cap);
void jobq_destroy(struct lb_jobq *q);

/* blocheaza cat e plina; 0 = pus, -1 = coada oprita */
int jobq_push(struct lb_jobq *q, const struct lb_job *job);

/* nu blocheaza niciodata; 0 = pus, 1 = plina, -1 = coada oprita */
int jobq_try_push(struct lb_jobq *q, const struct lb_job *job);

/* blocheaza cat e goala; 0 = job scos, -1 = oprita si goala */
int jobq_pop(struct lb_jobq *q, struct lb_job *out);

/* trezeste pe toti; push refuza, pop goleste ce a ramas apoi intoarce -1 */
void jobq_stop(struct lb_jobq *q);

#endif
