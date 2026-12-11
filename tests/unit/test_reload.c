/* Teste pentru reload (C4) */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "config.h"
#include "reload.h"
#include "shm.h"

static void add_backend(struct lb_config *c, const char *name, const char *addr, uint32_t weight)
{
    struct lb_config_backend *b = &c->backends[c->n_backends++];
    snprintf(b->name, sizeof b->name, "%s", name);
    assert(parse_ip_port(addr, &b->addr) == 0);
    b->weight = weight;
}

static void base_config(struct lb_config *c)
{
    memset(c, 0, sizeof *c);
    assert(parse_ip_port("0.0.0.0:8080", &c->listen) == 0);
    c->workers = 1;
    c->algorithm = LB_ALGO_RR;
    add_backend(c, "web1", "127.0.0.1:9001", 1);
    add_backend(c, "web2", "127.0.0.1:9002", 1);
    add_backend(c, "web3", "127.0.0.1:9003", 1);
}

static int slot_of(const struct lb_shm *shm, const char *name)
{
    for (int i = 0; i < LB_MAX_BACKENDS; i++) {
        if (shm->backends[i].in_use && strcmp(shm->backends[i].name, name) == 0) {
            return i;
        }
    }
    return -1;
}

static void apply(struct lb_shm *shm, const struct lb_config *c)
{
    struct lb_reload_plan p;
    char err[128];
    assert(lb_reload_plan(shm, c, &p, err, sizeof err) == 0);
    assert(lb_reload_apply(shm, &p) == 0);
}

int main(void)
{
    char name[64];
    snprintf(name, sizeof name, "/lb_shm_test_reload_%d", (int)getpid());

    struct lb_config c;
    base_config(&c);
    struct lb_shm *shm = lb_shm_create(name, &c);
    assert(shm != NULL);
    uint64_t gen = atomic_load(&shm->generation);

    add_backend(&c, "web4", "127.0.0.1:9004", 1);
    apply(shm, &c);
    assert(atomic_load(&shm->generation) == gen + 1);
    assert(slot_of(shm, "web1") == 0 && slot_of(shm, "web2") == 1);
    assert(slot_of(shm, "web3") == 2 && slot_of(shm, "web4") == 3);
    assert(shm->backend_count == 4);

    c.backends[0].weight = 5;
    c.algorithm = LB_ALGO_LEASTCONN;
    apply(shm, &c);
    assert(shm->backends[0].weight == 5);
    assert(atomic_load(&shm->algorithm) == LB_ALGO_LEASTCONN);

    atomic_store(&shm->backends[1].active_conns, 1);
    struct lb_config d = c;
    d.n_backends = 0;
    add_backend(&d, "web1", "127.0.0.1:9001", 5);
    add_backend(&d, "web3", "127.0.0.1:9003", 1);
    add_backend(&d, "web4", "127.0.0.1:9004", 1);
    apply(shm, &d);
    assert(shm->backends[1].in_use == 0 && slot_of(shm, "web2") == -1);
    add_backend(&d, "web5", "127.0.0.1:9005", 1);
    apply(shm, &d);
    assert(slot_of(shm, "web5") == 4);

    atomic_store(&shm->backends[1].active_conns, 0);
    add_backend(&d, "web6", "127.0.0.1:9006", 1);
    apply(shm, &d);
    assert(slot_of(shm, "web6") == 1);
    assert(atomic_load(&shm->backends[1].total_conns) == 0);

    for (int i = 0; i < LB_MAX_BACKENDS; i++) {
        if (!shm->backends[i].in_use) {
            atomic_store(&shm->backends[i].active_conns, 1);
        }
    }
    struct lb_backend before[LB_MAX_BACKENDS];
    memcpy(before, shm->backends, sizeof before);
    uint64_t g = atomic_load(&shm->generation);
    add_backend(&d, "web7", "127.0.0.1:9007", 1);
    struct lb_reload_plan p;
    char err[128];
    assert(lb_reload_plan(shm, &d, &p, err, sizeof err) == -1);
    assert(strstr(err, "web7") != NULL);
    assert(atomic_load(&shm->generation) == g);
    assert(memcmp(before, shm->backends, sizeof before) == 0);

    assert(lb_shm_destroy(shm, name) == 0);
    printf("test_reload: all passed\n");
    return 0;
}
