#ifndef LB_RELOAD_H
#define LB_RELOAD_H

#include <stddef.h>
#include <stdint.h>

#include "config.h"
#include "lb_shm.h"

enum lb_plan_action {
    LB_PLAN_FREE,
    LB_PLAN_KEEP,
    LB_PLAN_ADD,
    LB_PLAN_REMOVE
};

struct lb_reload_plan {
    int                      action[LB_MAX_BACKENDS];
    struct lb_config_backend b[LB_MAX_BACKENDS];
    int                      algorithm;
    uint32_t                 backend_count;
    int                      kept, added, removed;
};

int lb_reload_plan(const struct lb_shm *shm, const struct lb_config *nw,
                   struct lb_reload_plan *plan, char *err, size_t errlen);

int lb_reload_apply(struct lb_shm *shm, const struct lb_reload_plan *plan);

/* 0 = aplicat, 1 = respins (nimic schimbat, motivul in err), -1 = fatal */
int lb_reload(const char *path, struct lb_config *cur, struct lb_shm *shm, char *err, size_t errlen);

#endif
