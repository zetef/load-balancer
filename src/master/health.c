/* Health checker (C5): K threaduri consuma joburi dintr-o coada marginita */
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "health.h"
#include "supervisor.h"

int hc_check(const struct sockaddr_in *a, int timeout_ms)
{
    /* CLOEXEC: threadul principal poate face fork pentru un worker oricand */
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd == -1) {
        return -1;
    }

    int rc = connect(fd, (const struct sockaddr *)a, sizeof *a);
    if (rc == -1 && errno == EINPROGRESS) {
        int64_t deadline = lb_now_ms() + timeout_ms;
        for (;;) {
            int64_t left = deadline - lb_now_ms();
            if (left < 0) {
                left = 0;
            }
            struct pollfd p = { .fd = fd, .events = POLLOUT };
            int n = poll(&p, 1, (int)left);
            if (n == -1 && errno == EINTR) {
                continue;
            }
            if (n == -1) {
                break;
            }
            if (n == 0) {
                errno = ETIMEDOUT;
                break;
            }
            /* rezultatul connect-ului e in SO_ERROR, nu in revents */
            int e = 0;
            socklen_t len = sizeof e;
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &len) == -1) {
                break;
            }
            if (e != 0) {
                errno = e;
                break;
            }
            rc = 0;
            break;
        }
    }

    int saved = errno;
    close(fd);
    errno = saved;
    return rc == 0 ? 0 : -1;
}

static const char *health_name(int s)
{
    return s == LB_HEALTH_UP ? "UP" : "DOWN";
}

static const char *admin_name(int s)
{
    return s == LB_ADMIN_DISABLED ? "DISABLED" : s == LB_ADMIN_DRAIN ? "DRAIN" : "ENABLED";
}

/* cu table_mutex tinut */
static void apply_result(struct lb_hc *hc, const struct lb_job *j, int ok, int err)
{
    struct lb_hc_slot *sl = &hc->slot[j->slot];
    if (j->epoch != sl->epoch) {
        hc->stale++;
        fprintf(stderr, "lb: hc: [%d] stale result discarded (slot changed by reload)\n", j->slot);
        return;
    }
    sl->pending = 0;
    hc->checks++;

    struct lb_backend *b = &hc->shm->backends[j->slot];
    if (ok) {
        if (b->hc_consecutive_ok < UINT32_MAX) {
            b->hc_consecutive_ok++;
        }
        b->hc_consecutive_fail = 0;
    } else {
        if (b->hc_consecutive_fail < UINT32_MAX) {
            b->hc_consecutive_fail++;
        }
        b->hc_consecutive_ok = 0;
    }

    /* strerror_r (varianta GNU): strerror nu e garantat thread-safe */
    char buf[128];
    const char *why = ok ? "ok" : strerror_r(err, buf, sizeof buf);
    if (hc->verbose) {
        fprintf(stderr, "lb: hc: [%d] %s %s (ok %u, fail %u) tid %d\n", j->slot, sl->name, why,
                b->hc_consecutive_ok, b->hc_consecutive_fail, (int)gettid());
    }

    /* histerezis: DOWN dupa fall esecuri la rand, UP dupa rise succese la rand */
    int cur = atomic_load_explicit(&b->health_state, memory_order_relaxed);
    int next = cur;
    if (cur == LB_HEALTH_UP && b->hc_consecutive_fail >= (uint32_t)hc->fall) {
        next = LB_HEALTH_DOWN;
    } else if (cur == LB_HEALTH_DOWN && b->hc_consecutive_ok >= (uint32_t)hc->rise) {
        next = LB_HEALTH_UP;
    }
    if (next == cur) {
        return;
    }
    /* doar health_state (decizia 5); admin_state are alt scriitor si castiga la pick */
    atomic_store_explicit(&b->health_state, next, memory_order_relaxed);

    int admin = atomic_load_explicit(&b->admin_state, memory_order_relaxed);
    char ip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &sl->addr.sin_addr, ip, sizeof ip);
    fprintf(stderr, "lb: hc: [%d] %s %s:%u %s -> %s after %u %s (%s)%s%s%s\n",
            j->slot, sl->name, ip, ntohs(sl->addr.sin_port), health_name(cur), health_name(next),
            ok ? b->hc_consecutive_ok : b->hc_consecutive_fail, ok ? "successes" : "failures", why,
            admin != LB_ADMIN_ENABLED ? ", admin " : "",
            admin != LB_ADMIN_ENABLED ? admin_name(admin) : "",
            admin != LB_ADMIN_ENABLED ? " wins, health result kept aside" : "");
}

static void *hc_thread(void *arg)
{
    struct lb_hc *hc = arg;
    struct lb_job j;
    while (jobq_pop(&hc->q, &j) == 0) {
        if (atomic_load(&hc->stopping)) {
            continue;
        }
        /* fara niciun lock in timpul check-ului */
        int ok = hc_check(&j.addr, j.timeout_ms) == 0;
        int err = ok ? 0 : errno;

        pthread_mutex_lock(&hc->table_mutex);
        apply_result(hc, &j, ok, err);
        pthread_mutex_unlock(&hc->table_mutex);
    }
    return NULL;
}

void lb_hc_lock(struct lb_hc *hc)
{
    pthread_mutex_lock(&hc->table_mutex);
}

void lb_hc_unlock(struct lb_hc *hc)
{
    pthread_mutex_unlock(&hc->table_mutex);
}

int lb_hc_sync(struct lb_hc *hc, const struct lb_config *cfg)
{
    int interval_changed = hc->interval_ms != cfg->hc_interval_ms;
    hc->interval_ms = cfg->hc_interval_ms;
    hc->timeout_ms = cfg->hc_timeout_ms;
    hc->rise = cfg->hc_rise;
    hc->fall = cfg->hc_fall;

    /* doar masterul scrie campurile structurale, deci le citim fara lock-ul din shm */
    for (int s = 0; s < LB_MAX_BACKENDS; s++) {
        struct lb_backend *b = &hc->shm->backends[s];
        struct lb_hc_slot *sl = &hc->slot[s];
        int in_use = b->in_use != 0;
        int same_addr = sl->addr.sin_addr.s_addr == b->addr.sin_addr.s_addr &&
                        sl->addr.sin_port == b->addr.sin_port;
        if (in_use == sl->in_use && (!in_use || (same_addr && strncmp(sl->name, b->name, LB_NAME_LEN) == 0))) {
            continue;
        }
        /* jobul in zbor pentru vechiul epoch va fi aruncat */
        sl->epoch++;
        sl->pending = 0;
        if (in_use && sl->in_use && !same_addr) {
            b->hc_consecutive_ok = 0;
            b->hc_consecutive_fail = 0;
        }
        sl->in_use = in_use;
        memcpy(sl->name, b->name, LB_NAME_LEN);
        sl->name[LB_NAME_LEN - 1] = '\0';
        sl->addr = b->addr;
    }
    return interval_changed;
}

int lb_hc_tick(struct lb_hc *hc)
{
    int queued = 0;
    pthread_mutex_lock(&hc->table_mutex);
    for (int s = 0; s < LB_MAX_BACKENDS; s++) {
        struct lb_hc_slot *sl = &hc->slot[s];
        if (!sl->in_use || sl->pending) {
            continue;
        }
        struct lb_job j = {
            .slot = s, .epoch = sl->epoch, .addr = sl->addr, .timeout_ms = (int)hc->timeout_ms,
        };
        /* try_push: bucla masterului nu are voie sa astepte dupa pool */
        int rc = jobq_try_push(&hc->q, &j);
        if (rc == 0) {
            sl->pending = 1;
            queued++;
        } else if (rc == 1) {
            hc->skipped++;
            fprintf(stderr, "lb: hc: queue full, [%d] %s skipped this round\n", s, sl->name);
        }
    }
    pthread_mutex_unlock(&hc->table_mutex);
    return queued;
}

int lb_hc_start(struct lb_hc *hc, struct lb_shm *shm, const struct lb_config *cfg, int verbose)
{
    memset(hc, 0, sizeof *hc);
    hc->shm = shm;
    hc->verbose = verbose;
    atomic_init(&hc->stopping, 0);

    int rc = pthread_mutex_init(&hc->table_mutex, NULL);
    if (rc != 0) {
        errno = rc;
        return -1;
    }
    rc = jobq_init(&hc->q, LB_JOBQ_CAP);
    if (rc != 0) {
        pthread_mutex_destroy(&hc->table_mutex);
        errno = rc;
        return -1;
    }
    lb_hc_lock(hc);
    lb_hc_sync(hc, cfg);
    lb_hc_unlock(hc);

    for (int i = 0; i < LB_HC_THREADS; i++) {
        rc = pthread_create(&hc->tid[i], NULL, hc_thread, hc);
        if (rc != 0) {
            lb_hc_stop(hc);
            errno = rc;
            return -1;
        }
        hc->n_threads++;
    }

    long rounds = (cfg->n_backends + LB_HC_THREADS - 1) / LB_HC_THREADS;
    fprintf(stderr, "lb: hc: %d threads, interval %ld ms, timeout %ld ms, rise %d, fall %d\n",
            hc->n_threads, hc->interval_ms, hc->timeout_ms, hc->rise, hc->fall);
    if (rounds * hc->timeout_ms >= hc->interval_ms) {
        fprintf(stderr, "lb: hc: warning: %ld * %ld ms >= interval, a round of timeouts is late\n",
                rounds, hc->timeout_ms);
    }
    return 0;
}

void lb_hc_stop(struct lb_hc *hc)
{
    atomic_store(&hc->stopping, 1);
    jobq_stop(&hc->q);
    /* un thread in mijlocul unui check termina in cel mult timeout_ms */
    for (int i = 0; i < hc->n_threads; i++) {
        pthread_join(hc->tid[i], NULL);
    }
    hc->n_threads = 0;
    jobq_destroy(&hc->q);
    pthread_mutex_destroy(&hc->table_mutex);
}
