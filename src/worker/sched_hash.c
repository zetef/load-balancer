/* IP hash: FNV-1a over the 4 address bytes, then the k-th usable backend. */
#include "lb_sched.h"

#include <stddef.h>

uint32_t lb_fnv1a(const void *data, size_t len)
{
    const unsigned char *p = data;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

static int hash_init(void **state)
{
    *state = NULL;
    return 0;
}

static void hash_destroy(void *state)
{
    (void)state;
}

static int hash_pick(void *state, const struct lb_table *t,
                     const struct sockaddr_in *client, uint64_t exclude)
{
    (void)state;
    int up[LB_MAX_BACKENDS];
    unsigned n = 0;
    for (int i = 0; i < LB_MAX_BACKENDS; i++)
        if (!((exclude >> i) & 1) && lb_table_usable(t, i))
            up[n++] = i;
    if (n == 0)
        return -1;
    /* port left out: it changes on every connection */
    uint32_t h = client != NULL
        ? lb_fnv1a(&client->sin_addr.s_addr, sizeof client->sin_addr.s_addr) : 0;
    return up[h % n];
}

const struct lb_sched_ops lb_sched_hash = {
    .name    = "iphash",
    .init    = hash_init,
    .destroy = hash_destroy,
    .pick    = hash_pick,
};
