#ifndef LB_ADMIN_H
#define LB_ADMIN_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "config.h"
#include "lb_shm.h"
#include "stats.h"
#include "supervisor.h"

#define LB_ADMIN_MAX_CLIENTS 8
#define LB_ADMIN_LINE_LEN    512
/* 64 de linii sub 320 de octeti + antetul si linia de status */
#define LB_ADMIN_OUT_LEN     (64 * 320 + 512)
/* pentru toata conversatia, nu se prelungeste la fiecare octet */
#define LB_ADMIN_TIMEOUT_MS  5000

/* 0 = aplicat, 1 = respins (motivul in err), -1 = fatal */
typedef int (*lb_admin_reload_fn)(void *arg, char *err, size_t errlen);

struct lb_admin_ctx {
    struct lb_shm              *shm;
    const struct lb_supervisor *sup;
    const struct lb_stats      *stats;
    lb_admin_reload_fn          reload;
    void                       *reload_arg;
};

struct lb_admin_client {
    int     fd;             /* -1 = loc liber */
    pid_t   pid;
    uid_t   uid;
    int64_t deadline_ms;
    int     replying;
    int     overflow;
    size_t  in_len;
    size_t  out_len;
    size_t  out_off;
    char    in[LB_ADMIN_LINE_LEN];
    char    out[LB_ADMIN_OUT_LEN];
};

struct lb_admin {
    int                    lfd;
    int                    ep;
    char                   path[LB_ADMIN_PATH_LEN];
    dev_t                  dev;
    ino_t                  ino;
    long                   timeout_ms;
    struct lb_admin_ctx    ctx;
    struct lb_admin_client clients[LB_ADMIN_MAX_CLIENTS];
};

/* Inainte de orice thread (umask) si inainte de shm (dovada ca nu ruleaza alt master).
 * 0 sau -1, cu mesajul deja scris. */
int lb_admin_open(struct lb_admin *a, const char *path);

/* Adauga socketul in epoll-ul masterului. 0 sau -1 cu errno. */
int lb_admin_start(struct lb_admin *a, int ep, const struct lb_admin_ctx *ctx);

/* 1 = fd era al adminului si a fost tratat */
int lb_admin_event(struct lb_admin *a, int fd);

/* inchide clientii expirati */
void lb_admin_tick(struct lb_admin *a);

/* ms pana la primul deadline, -1 = niciun client */
long lb_admin_next_timeout_ms(const struct lb_admin *a);

/* inchide tot si sterge calea, daca e inca a noastra */
void lb_admin_close(struct lb_admin *a);

#endif
