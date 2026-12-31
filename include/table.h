#ifndef LB_TABLE_H
#define LB_TABLE_H

#include <stdint.h>
#include <netinet/in.h>

#include "lb_shm.h"

/* Worker view of the backend table (decision 10): structural fields are
 * copied under the lock on a generation change, states are read live. */
struct lb_table {
    struct lb_shm     *shm;
    uint64_t           generation;
    int                algorithm;
    uint32_t           in_use[LB_MAX_BACKENDS];
    struct sockaddr_in addr[LB_MAX_BACKENDS];
    char               name[LB_MAX_BACKENDS][LB_NAME_LEN];
};

/* Maps an existing region read-write. NULL on error (message printed). */
struct lb_shm *lb_table_attach(const char *name);
void lb_table_detach(struct lb_shm *shm);

/* 1 = copied a new generation, 0 = unchanged, -1 = lock failed */
int lb_table_refresh(struct lb_table *t);

/* in_use, UP and ENABLED */
int lb_table_usable(const struct lb_table *t, int i);

int lb_table_disabled(const struct lb_table *t, int i);

/* active_conns: +1 when picked, -1 when given back. total_conns: only the
 * connects that worked. */
void lb_backend_acquire(const struct lb_table *t, int i);
void lb_backend_connected(const struct lb_table *t, int i);
void lb_backend_release(const struct lb_table *t, int i);

#endif
