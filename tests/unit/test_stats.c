/* Teste pentru ratele din show stats (C7) */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "stats.h"

static struct lb_shm shm;
static struct lb_stats st;

static void put(int i, const char *name)
{
    struct lb_backend *b = &shm.backends[i];
    snprintf(b->name, sizeof b->name, "%s", name);
    b->in_use = 1;
    atomic_store(&b->total_conns, 0);
    atomic_store(&b->bytes_in, 0);
    atomic_store(&b->bytes_out, 0);
}

static void add(int i, uint64_t conns, uint64_t in, uint64_t out)
{
    atomic_fetch_add(&shm.backends[i].total_conns, conns);
    atomic_fetch_add(&shm.backends[i].bytes_in, in);
    atomic_fetch_add(&shm.backends[i].bytes_out, out);
}

static int near(double a, double b)
{
    return a > b - 0.001 && a < b + 0.001;
}

static int zero(int i)
{
    return near(st.slot[i].cps, 0) && near(st.slot[i].in_bps, 0) && near(st.slot[i].out_bps, 0);
}

int main(void)
{
    put(0, "web1");
    put(1, "web2");
    add(0, 1000, 1 << 30, 1 << 20);

    /* ce era in contoare la pornire nu e rata */
    lb_stats_init(&st, &shm, 5000);
    assert(st.start_ms == 5000 && zero(0) && zero(1));

    add(0, 10, 1048576, 2048);
    lb_stats_sample(&st, &shm, 6000);
    assert(near(st.slot[0].cps, 10) && near(st.slot[0].in_bps, 1048576) && near(st.slot[0].out_bps, 2048));
    assert(zero(1));

    /* tick intarziat: se imparte la timpul real, nu la 1 s */
    add(0, 10, 1000, 0);
    lb_stats_sample(&st, &shm, 8500);
    assert(near(st.slot[0].cps, 4) && near(st.slot[0].in_bps, 400));

    /* fara trafic rata revine la 0; acelasi moment nu imparte la 0 */
    lb_stats_sample(&st, &shm, 9500);
    assert(zero(0));
    add(0, 5, 0, 0);
    lb_stats_sample(&st, &shm, 9500);
    assert(zero(0));
    lb_stats_sample(&st, &shm, 10500);
    assert(near(st.slot[0].cps, 5));

    /* slot refolosit de alt backend: porneste de la 0 imediat dupa reload */
    put(0, "web9");
    lb_stats_sync(&st, &shm, 10600);
    assert(zero(0) && strcmp(st.slot[0].name, "web9") == 0);
    add(0, 9, 0, 0);
    lb_stats_sample(&st, &shm, 11500);
    assert(near(st.slot[0].cps, 10));

    /* scos si adaugat iar cu acelasi nume, contoare de la 0 */
    shm.backends[0].in_use = 0;
    lb_stats_sync(&st, &shm, 11600);
    assert(!st.slot[0].in_use);
    put(0, "web9");
    lb_stats_sync(&st, &shm, 11700);
    assert(st.slot[0].in_use && zero(0) && st.slot[0].total == 0);

    /* contor scazut fara sync: 0, nu 1.8e19 */
    add(0, 100, 100, 100);
    lb_stats_sample(&st, &shm, 12700);
    put(0, "web9");
    lb_stats_sample(&st, &shm, 13700);
    assert(zero(0));

    printf("test_stats: all passed\n");
    return 0;
}
