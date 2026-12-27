/* Reload (C4) */
#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "log.h"
#include "reload.h"
#include "shm.h"

static const char *algo_name(int a)
{
    switch (a) {
    case LB_ALGO_RR:        return "rr";
    case LB_ALGO_LEASTCONN: return "leastconn";
    case LB_ALGO_IPHASH:    return "iphash";
    default:                return "?";
    }
}

static int find_live(const struct lb_shm *shm, const char *name)
{
    for (int i = 0; i < LB_MAX_BACKENDS; i++) {
        if (shm->backends[i].in_use && strncmp(shm->backends[i].name, name, LB_NAME_LEN) == 0) {
            return i;
        }
    }
    return -1;
}

static uint32_t active(const struct lb_shm *shm, int s)
{
    return atomic_load_explicit(&shm->backends[s].active_conns, memory_order_relaxed);
}

/* decizia 2 */
static int slot_free(const struct lb_shm *shm, const struct lb_reload_plan *p, int s)
{
    return p->action[s] == LB_PLAN_FREE && !shm->backends[s].in_use && active(shm, s) == 0;
}

int lb_reload_plan(const struct lb_shm *shm, const struct lb_config *nw,
                   struct lb_reload_plan *p, char *err, size_t errlen)
{
    memset(p, 0, sizeof *p);
    int placed[LB_MAX_BACKENDS] = { 0 };

    for (int j = 0; j < nw->n_backends; j++) {
        int s = find_live(shm, nw->backends[j].name);
        if (s >= 0) {
            p->action[s] = LB_PLAN_KEEP;
            p->b[s] = nw->backends[j];
            placed[j] = 1;
            p->kept++;
        }
    }

    for (int s = 0; s < LB_MAX_BACKENDS; s++) {
        if (shm->backends[s].in_use && p->action[s] != LB_PLAN_KEEP) {
            p->action[s] = LB_PLAN_REMOVE;
            p->removed++;
        }
    }

    int next = 0;
    for (int j = 0; j < nw->n_backends; j++) {
        if (placed[j]) {
            continue;
        }
        while (next < LB_MAX_BACKENDS && !slot_free(shm, p, next)) {
            next++;
        }
        if (next == LB_MAX_BACKENDS) {
            snprintf(err, errlen, "no free slot for backend %s (removed backends still have connections)",
                     nw->backends[j].name);
            return -1;
        }
        p->action[next] = LB_PLAN_ADD;
        p->b[next] = nw->backends[j];
        p->added++;
        next++;
    }

    p->algorithm = nw->algorithm;
    for (int s = 0; s < LB_MAX_BACKENDS; s++) {
        if (p->action[s] == LB_PLAN_KEEP || p->action[s] == LB_PLAN_ADD) {
            p->backend_count = (uint32_t)s + 1;
        }
    }
    return 0;
}

static void reset_backend(struct lb_backend *b)
{
    atomic_store_explicit(&b->health_state, LB_HEALTH_UP, memory_order_relaxed);
    atomic_store_explicit(&b->admin_state, LB_ADMIN_ENABLED, memory_order_relaxed);
    b->hc_consecutive_ok = 0;
    b->hc_consecutive_fail = 0;
    atomic_store_explicit(&b->total_conns, 0, memory_order_relaxed);
    atomic_store_explicit(&b->passive_failures, 0, memory_order_relaxed);
    atomic_store_explicit(&b->bytes_in, 0, memory_order_relaxed);
    atomic_store_explicit(&b->bytes_out, 0, memory_order_relaxed);
}

/* si repair la EOWNERDEAD */
static void write_plan(struct lb_shm *shm, const void *arg)
{
    const struct lb_reload_plan *p = arg;
    for (int s = 0; s < LB_MAX_BACKENDS; s++) {
        struct lb_backend *b = &shm->backends[s];
        switch (p->action[s]) {
        case LB_PLAN_ADD:
            snprintf(b->name, sizeof b->name, "%s", p->b[s].name);
            reset_backend(b);
            /* fall through */
        case LB_PLAN_KEEP:
            b->addr = p->b[s].addr;
            b->weight = p->b[s].weight;
            b->in_use = 1;
            break;
        default:
            b->in_use = 0;
            break;
        }
    }
    shm->backend_count = p->backend_count;
    atomic_store_explicit(&shm->algorithm, p->algorithm, memory_order_relaxed);
}

int lb_reload_apply(struct lb_shm *shm, const struct lb_reload_plan *p)
{
    int rc = lb_shm_lock(shm, write_plan, p);
    if (rc != 0) {
        return rc;
    }
    write_plan(shm, p);
    atomic_fetch_add_explicit(&shm->generation, 1, memory_order_release);
    return lb_shm_unlock(shm);
}

/* deciziile 14 si 18 */
static void keep_restart_fields(const struct lb_config *cur, struct lb_config *nw)
{
    if (cur->listen.sin_addr.s_addr != nw->listen.sin_addr.s_addr ||
        cur->listen.sin_port != nw->listen.sin_port) {
        lb_log(LB_LOG_WARN, "reload: listen changed, needs a restart, ignored");
        nw->listen = cur->listen;
    }
    if (cur->workers != nw->workers) {
        lb_log(LB_LOG_WARN, "reload: workers changed, needs a restart, ignored");
        nw->workers = cur->workers;
    }
    if (cur->connect_timeout_ms != nw->connect_timeout_ms ||
        cur->idle_timeout_ms != nw->idle_timeout_ms) {
        lb_log(LB_LOG_WARN, "reload: timeout changed, needs a restart, ignored");
        nw->connect_timeout_ms = cur->connect_timeout_ms;
        nw->idle_timeout_ms = cur->idle_timeout_ms;
    }
    if (strcmp(cur->admin_socket, nw->admin_socket) != 0) {
        lb_log(LB_LOG_WARN, "reload: admin_socket changed, needs a restart, ignored");
        memcpy(nw->admin_socket, cur->admin_socket, sizeof nw->admin_socket);
    }
    if (cur->log_level != nw->log_level || strcmp(cur->log_file, nw->log_file) != 0) {
        lb_log(LB_LOG_WARN, "reload: log_level or log_file changed, needs a restart, ignored");
        nw->log_level = cur->log_level;
        memcpy(nw->log_file, cur->log_file, sizeof nw->log_file);
    }
}

static void log_plan(const struct lb_shm *shm, const struct lb_reload_plan *p)
{
    for (int s = 0; s < LB_MAX_BACKENDS; s++) {
        const struct lb_backend *old = &shm->backends[s];
        const struct lb_config_backend *nb = &p->b[s];
        char ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &nb->addr.sin_addr, ip, sizeof ip);

        switch (p->action[s]) {
        case LB_PLAN_KEEP:
            if (old->weight != nb->weight || old->addr.sin_addr.s_addr != nb->addr.sin_addr.s_addr ||
                old->addr.sin_port != nb->addr.sin_port) {
                lb_log(LB_LOG_INFO, "reload:   [%d] %s updated: %s:%u weight %u",
                       s, nb->name, ip, ntohs(nb->addr.sin_port), nb->weight);
            } else {
                lb_log(LB_LOG_INFO, "reload:   [%d] %s kept", s, nb->name);
            }
            break;
        case LB_PLAN_ADD:
            lb_log(LB_LOG_INFO, "reload:   [%d] %s added: %s:%u weight %u",
                   s, nb->name, ip, ntohs(nb->addr.sin_port), nb->weight);
            break;
        case LB_PLAN_REMOVE:
            lb_log(LB_LOG_INFO, "reload:   [%d] %s removed, active_conns %u%s", s, old->name,
                   active(shm, s), active(shm, s) ? " (slot reused only at 0)" : "");
            break;
        default:
            if (active(shm, s) > 0) {
                lb_log(LB_LOG_INFO, "reload:   [%d] %s still draining, active_conns %u",
                       s, old->name, active(shm, s));
            }
            break;
        }
    }
}

int lb_reload(const char *path, struct lb_config *cur, struct lb_shm *shm, char *err, size_t errlen)
{
    unsigned long long gen = atomic_load_explicit(&shm->generation, memory_order_relaxed);
    struct lb_config nw;

    if (lb_config_load(path, &nw, err, errlen) == -1) {
        lb_log(LB_LOG_ERROR, "reload rejected: %s (generation stays %llu)", err, gen);
        return 1;
    }
    keep_restart_fields(cur, &nw);

    struct lb_reload_plan plan;
    if (lb_reload_plan(shm, &nw, &plan, err, errlen) == -1) {
        lb_log(LB_LOG_ERROR, "reload rejected: %s (generation stays %llu)", err, gen);
        return 1;
    }
    if (plan.algorithm != atomic_load_explicit(&shm->algorithm, memory_order_relaxed)) {
        lb_log(LB_LOG_INFO, "reload: algorithm %s -> %s",
               algo_name(atomic_load_explicit(&shm->algorithm, memory_order_relaxed)),
               algo_name(plan.algorithm));
    }
    log_plan(shm, &plan);

    int rc = lb_reload_apply(shm, &plan);
    if (rc != 0) {
        errno = rc;
        return -1;
    }
    *cur = nw;
    lb_log(LB_LOG_INFO, "reload done: generation %llu, %d kept, %d added, %d removed",
           (unsigned long long)atomic_load_explicit(&shm->generation, memory_order_relaxed),
           plan.kept, plan.added, plan.removed);
    return 0;
}
