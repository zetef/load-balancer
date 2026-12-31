#include "table.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "log.h"
#include "shm.h"

struct lb_shm *lb_table_attach(const char *name)
{
    /* no O_CREAT: only the master creates the region */
    int fd = shm_open(name, O_RDWR, 0);
    if (fd == -1) {
        lb_log(LB_LOG_ERROR, "shm_open %s: %s", name, strerror(errno));
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) == -1) {
        lb_log(LB_LOG_ERROR, "fstat: %s", strerror(errno));
        close(fd);
        return NULL;
    }
    if ((size_t)st.st_size < lb_shm_size()) {
        lb_log(LB_LOG_ERROR, "shm is %lld bytes, expected %zu",
               (long long)st.st_size, lb_shm_size());
        close(fd);
        return NULL;
    }
    void *p = mmap(NULL, lb_shm_size(), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    int saved = errno;
    close(fd);
    if (p == MAP_FAILED) {
        lb_log(LB_LOG_ERROR, "mmap: %s", strerror(saved));
        return NULL;
    }
    struct lb_shm *shm = p;
    if (shm->version != LB_SHM_VERSION) {
        lb_log(LB_LOG_ERROR, "shm version %u, expected %d",
               shm->version, LB_SHM_VERSION);
        munmap(p, lb_shm_size());
        return NULL;
    }
    return shm;
}

void lb_table_detach(struct lb_shm *shm)
{
    if (shm != NULL)
        munmap(shm, lb_shm_size());
}

int lb_table_refresh(struct lb_table *t)
{
    struct lb_shm *shm = t->shm;
    uint64_t gen = atomic_load_explicit(&shm->generation, memory_order_acquire);
    if (gen == t->generation)
        return 0;
    if (lb_shm_lock(shm, NULL, NULL) != 0)
        return -1;
    t->generation = atomic_load_explicit(&shm->generation, memory_order_acquire);
    t->algorithm = atomic_load_explicit(&shm->algorithm, memory_order_relaxed);
    for (int i = 0; i < LB_MAX_BACKENDS; i++) {
        const struct lb_backend *b = &shm->backends[i];
        t->in_use[i] = b->in_use;
        t->addr[i] = b->addr;
        memcpy(t->name[i], b->name, LB_NAME_LEN);
        t->name[i][LB_NAME_LEN - 1] = '\0';
    }
    lb_shm_unlock(shm);
    return 1;
}

int lb_table_usable(const struct lb_table *t, int i)
{
    const struct lb_backend *b = &t->shm->backends[i];
    return t->in_use[i]
        && atomic_load_explicit(&b->health_state, memory_order_relaxed) == LB_HEALTH_UP
        && atomic_load_explicit(&b->admin_state, memory_order_relaxed) == LB_ADMIN_ENABLED;
}

int lb_table_disabled(const struct lb_table *t, int i)
{
    return atomic_load_explicit(&t->shm->backends[i].admin_state,
                                memory_order_relaxed) == LB_ADMIN_DISABLED;
}

/* counters publish nothing else: relaxed is enough */
void lb_backend_acquire(const struct lb_table *t, int i)
{
    atomic_fetch_add_explicit(&t->shm->backends[i].active_conns, 1, memory_order_relaxed);
}

void lb_backend_connected(const struct lb_table *t, int i)
{
    atomic_fetch_add_explicit(&t->shm->backends[i].total_conns, 1, memory_order_relaxed);
}

void lb_backend_release(const struct lb_table *t, int i)
{
    atomic_fetch_sub_explicit(&t->shm->backends[i].active_conns, 1, memory_order_relaxed);
}
