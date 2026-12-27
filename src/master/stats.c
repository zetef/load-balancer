/* Ratele din show stats (C7): masterul citeste contoarele din shm o data pe secunda */
#include <string.h>

#include "stats.h"

static uint64_t load(const _Atomic uint64_t *c)
{
    return atomic_load_explicit(c, memory_order_relaxed);
}

static void take(struct lb_stats_slot *s, const struct lb_backend *b, int64_t now_ms)
{
    s->t_ms = now_ms;
    s->total = load(&b->total_conns);
    s->bytes_in = load(&b->bytes_in);
    s->bytes_out = load(&b->bytes_out);
}

/* contoarele doar cresc; daca au scazut, slotul a fost refolosit */
static double rate(uint64_t prev, uint64_t now, int64_t dt_ms)
{
    return now > prev ? (double)(now - prev) * 1000.0 / (double)dt_ms : 0.0;
}

void lb_stats_sync(struct lb_stats *st, const struct lb_shm *shm, int64_t now_ms)
{
    for (int i = 0; i < LB_MAX_BACKENDS; i++) {
        const struct lb_backend *b = &shm->backends[i];
        struct lb_stats_slot *s = &st->slot[i];
        if (!b->in_use) {
            s->in_use = 0;
            continue;
        }
        if (s->in_use && strncmp(s->name, b->name, LB_NAME_LEN) == 0) {
            continue;
        }
        memset(s, 0, sizeof *s);
        s->in_use = 1;
        memcpy(s->name, b->name, LB_NAME_LEN);
        take(s, b, now_ms);
    }
}

void lb_stats_init(struct lb_stats *st, const struct lb_shm *shm, int64_t now_ms)
{
    memset(st, 0, sizeof *st);
    st->start_ms = now_ms;
    lb_stats_sync(st, shm, now_ms);
}

void lb_stats_sample(struct lb_stats *st, const struct lb_shm *shm, int64_t now_ms)
{
    lb_stats_sync(st, shm, now_ms);
    for (int i = 0; i < LB_MAX_BACKENDS; i++) {
        struct lb_stats_slot *s = &st->slot[i];
        int64_t dt = now_ms - s->t_ms;
        if (!s->in_use || dt <= 0) {
            continue;
        }
        struct lb_stats_slot prev = *s;
        take(s, &shm->backends[i], now_ms);
        s->cps = rate(prev.total, s->total, dt);
        s->in_bps = rate(prev.bytes_in, s->bytes_in, dt);
        s->out_bps = rate(prev.bytes_out, s->bytes_out, dt);
    }
}
