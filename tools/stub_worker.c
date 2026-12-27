/* Stub worker (C2, C3): se ataseaza la regiune si o afiseaza.
 *   stub_worker [--worker <i> --listen <ip:port> --shm <nume> --connect-timeout <ms> --idle-timeout <ms>]
 *               [--bump <slot>] [--lock-and-die] [--crash-after <s>] [--exit-after <s> <cod>] [--ignore-term]
 *               [--drain-ms <ms>] [--set-state <slot> disabled|drain|up] [--bump-rate <slot>] [--log-level <nivel>]
 * Test de versiune: compileaza cu -DSTUB_EXPECT_VERSION=2 (comanda e in documentul C1-C2). */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "log.h"
#include "shm.h"

#ifndef STUB_EXPECT_VERSION
#define STUB_EXPECT_VERSION LB_SHM_VERSION
#endif

/* Campurile structurale, copiate sub lock la schimbarea generation (decizia 10) */
struct local_copy {
    uint64_t           generation;
    uint32_t           count;
    char               name[LB_MAX_BACKENDS][LB_NAME_LEN];
    struct sockaddr_in addr[LB_MAX_BACKENDS];
    uint32_t           weight[LB_MAX_BACKENDS];
    uint32_t           in_use[LB_MAX_BACKENDS];
};

static void usage(const char *prog)
{
    fprintf(stderr, "usage: %s [--worker <i>] [--listen <ip:port>] [--shm <name>]\n"
                    "       [--connect-timeout <ms>] [--idle-timeout <ms>]\n"
                    "       [--bump <slot>] [--lock-and-die]\n"
                    "       [--crash-after <s>] [--exit-after <s> <code>] [--ignore-term]\n"
                    "       [--drain-ms <ms>] [--set-state <slot> disabled|drain|up]\n"
                    "       [--bump-rate <slot>] [--log-level error|warn|info|debug]\n", prog);
    exit(2);
}

static long arg_long(const char *prog, const char *opt, const char *s, long min, long max)
{
    char *end;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (*s == '\0' || *end != '\0' || errno != 0 || v < min || v > max) {
        fprintf(stderr, "stub: %s needs a number %ld..%ld, got '%s'\n", opt, min, max, s);
        usage(prog);
    }
    return v;
}

static long elapsed_s(const struct timespec *start)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long)(now.tv_sec - start->tv_sec);
}

static long long now_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

/* C7: 10 conexiuni si 1 MB pe secunda, din cat timp a trecut, nu din numarul de treziri */
#define RATE_CONNS 10
#define RATE_BYTES 1048576
static void bump_rate(struct lb_backend *b, long long elapsed_ms)
{
    static uint64_t conns, bytes;
    uint64_t c = (uint64_t)elapsed_ms * RATE_CONNS / 1000;
    uint64_t n = (uint64_t)elapsed_ms * RATE_BYTES / 1000;
    atomic_fetch_add_explicit(&b->total_conns, c - conns, memory_order_relaxed);
    atomic_fetch_add_explicit(&b->bytes_in, n - bytes, memory_order_relaxed);
    conns = c;
    bytes = n;
}

/* raise in loc de *(int *)0 = 0, care e UB */
static void crash_now(void)
{
    signal(SIGSEGV, SIG_DFL);
    raise(SIGSEGV);
    _exit(1);
}

/* Workerul doar citeste: la EOWNERDEAD n-are ce repara (repair = NULL) */
static int copy_table(struct lb_shm *shm, struct local_copy *lc)
{
    int rc = lb_shm_lock(shm, NULL, NULL);
    if (rc != 0) {
        return rc;
    }
    lc->generation = atomic_load_explicit(&shm->generation, memory_order_acquire);
    lc->count = shm->backend_count;
    if (lc->count > LB_MAX_BACKENDS) {
        lc->count = LB_MAX_BACKENDS;
    }
    for (uint32_t i = 0; i < LB_MAX_BACKENDS; i++) {
        memcpy(lc->name[i], shm->backends[i].name, LB_NAME_LEN);
        lc->name[i][LB_NAME_LEN - 1] = '\0';
        lc->addr[i]   = shm->backends[i].addr;
        lc->weight[i] = shm->backends[i].weight;
        lc->in_use[i] = shm->backends[i].in_use;
    }
    return lb_shm_unlock(shm);
}

static const char *health_name(int s)
{
    return s == LB_HEALTH_UP ? "UP" : s == LB_HEALTH_DOWN ? "DOWN" : "?";
}

static const char *admin_name(int s)
{
    switch (s) {
    case LB_ADMIN_ENABLED:  return "ENABLED";
    case LB_ADMIN_DISABLED: return "DISABLED";
    case LB_ADMIN_DRAIN:    return "DRAIN";
    default:                return "?";
    }
}

static const char *algo_name(int a)
{
    switch (a) {
    case LB_ALGO_RR:        return "rr";
    case LB_ALGO_LEASTCONN: return "leastconn";
    case LB_ALGO_IPHASH:    return "iphash";
    default:                return "?";
    }
}

/* starile nu cresc generation (sunt citite live): le comparam cu ultima afisare */
static int states_changed(struct lb_shm *shm, const struct local_copy *lc, int last[][2])
{
    int changed = 0;
    for (uint32_t i = 0; i < LB_MAX_BACKENDS; i++) {
        int h = lc->in_use[i] ? atomic_load_explicit(&shm->backends[i].health_state, memory_order_relaxed) : -1;
        int a = lc->in_use[i] ? atomic_load_explicit(&shm->backends[i].admin_state, memory_order_relaxed) : -1;
        if (h != last[i][0] || a != last[i][1]) {
            last[i][0] = h;
            last[i][1] = a;
            changed = 1;
        }
    }
    return changed;
}

static int parse_admin(const char *s)
{
    if (strcmp(s, "disabled") == 0) {
        return LB_ADMIN_DISABLED;
    }
    if (strcmp(s, "drain") == 0) {
        return LB_ADMIN_DRAIN;
    }
    if (strcmp(s, "up") == 0 || strcmp(s, "enabled") == 0) {
        return LB_ADMIN_ENABLED;
    }
    return -1;
}

static void print_table(struct lb_shm *shm, const struct local_copy *lc)
{
    printf("generation %llu, algorithm %s, backend_count %u\n",
           (unsigned long long)lc->generation,
           algo_name(atomic_load_explicit(&shm->algorithm, memory_order_relaxed)),
           lc->count);
    for (uint32_t i = 0; i < LB_MAX_BACKENDS; i++) {
        const struct lb_backend *b = &shm->backends[i];
        if (!lc->in_use[i]) {
            uint32_t a = atomic_load_explicit(&b->active_conns, memory_order_relaxed);
            if (a > 0) {
                printf("  [%u] %-12s removed (in_use 0), active_conns %u\n", i, lc->name[i], a);
            }
            continue;
        }
        char ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &lc->addr[i].sin_addr, ip, sizeof ip);
        printf("  [%u] %-12s %s:%u weight %u  %-4s %-8s active_conns %u\n",
               i, lc->name[i], ip, ntohs(lc->addr[i].sin_port), lc->weight[i],
               health_name(atomic_load_explicit(&b->health_state, memory_order_relaxed)),
               admin_name(atomic_load_explicit(&b->admin_state, memory_order_relaxed)),
               atomic_load_explicit(&b->active_conns, memory_order_relaxed));
    }
    fflush(stdout);
}

int main(int argc, char **argv)
{
    const char *name = LB_SHM_NAME;
    long bump_slot = -1;
    long rate_slot = -1;
    enum lb_log_level level = LB_LOG_INFO;
    int lock_and_die = 0;
    long worker = -1;           /* -1 = pornit de mana */
    long crash_after = -1;
    long exit_after = -1, exit_code = 0;
    int ignore_term = 0;
    long drain_ms = 0;
    long state_slot = -1;
    int state_value = -1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--shm") == 0 && i + 1 < argc) {
            name = argv[++i];
        } else if (strcmp(argv[i], "--bump") == 0 && i + 1 < argc) {
            bump_slot = arg_long(argv[0], "--bump", argv[++i], 0, LB_MAX_BACKENDS - 1);
        } else if (strcmp(argv[i], "--bump-rate") == 0 && i + 1 < argc) {
            rate_slot = arg_long(argv[0], "--bump-rate", argv[++i], 0, LB_MAX_BACKENDS - 1);
        } else if (strcmp(argv[i], "--log-level") == 0 && i + 1 < argc) {
            if (lb_log_parse_level(argv[++i], &level) == -1) {
                fprintf(stderr, "stub: --log-level needs error, warn, info or debug\n");
                usage(argv[0]);
            }
        } else if (strcmp(argv[i], "--lock-and-die") == 0) {
            lock_and_die = 1;
        } else if (strcmp(argv[i], "--worker") == 0 && i + 1 < argc) {
            worker = arg_long(argv[0], "--worker", argv[++i], 0, LB_MAX_WORKERS - 1);
        } else if ((strcmp(argv[i], "--listen") == 0 ||
                    strcmp(argv[i], "--connect-timeout") == 0 ||
                    strcmp(argv[i], "--idle-timeout") == 0) && i + 1 < argc) {
            i++;                /* stub-ul nu asculta pe niciun port */
        } else if (strcmp(argv[i], "--crash-after") == 0 && i + 1 < argc) {
            crash_after = arg_long(argv[0], "--crash-after", argv[++i], 0, 86400);
        } else if (strcmp(argv[i], "--exit-after") == 0 && i + 2 < argc) {
            exit_after = arg_long(argv[0], "--exit-after", argv[++i], 0, 86400);
            exit_code  = arg_long(argv[0], "--exit-after", argv[++i], 0, 255);
        } else if (strcmp(argv[i], "--ignore-term") == 0) {
            ignore_term = 1;
        } else if (strcmp(argv[i], "--set-state") == 0 && i + 2 < argc) {
            state_slot = arg_long(argv[0], "--set-state", argv[++i], 0, LB_MAX_BACKENDS - 1);
            state_value = parse_admin(argv[++i]);
            if (state_value == -1) {
                fprintf(stderr, "stub: --set-state needs disabled, drain or up\n");
                usage(argv[0]);
            }
        } else if (strcmp(argv[i], "--drain-ms") == 0 && i + 1 < argc) {
            drain_ms = arg_long(argv[0], "--drain-ms", argv[++i], 0, 600000);
        } else {
            usage(argv[0]);
        }
    }

    lb_log_init(level, "stub");
    printf("stub: pid %d ppid %d argv:", (int)getpid(), (int)getppid());
    for (int i = 0; i < argc; i++) {
        printf(" %s", argv[i]);
    }
    printf("\n");
    fflush(stdout);

    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    if (crash_after == 0) {
        crash_now();
    }
    if (exit_after == 0) {
        return (int)exit_code;
    }

    /* fara O_CREAT: daca masterul nu ruleaza, numele nu exista */
    int fd = shm_open(name, O_RDWR, 0);
    if (fd == -1) {
        if (errno == ENOENT) {
            fprintf(stderr, "stub: shm not found (%s): is the master running?\n", name);
        } else {
            fprintf(stderr, "stub: shm_open %s: %s\n", name, strerror(errno));
        }
        return 1;
    }

    /* mai mic decat structura = alt layout; accesul dupa capat ar da SIGBUS */
    struct stat st;
    if (fstat(fd, &st) == -1) {
        fprintf(stderr, "stub: fstat: %s\n", strerror(errno));
        close(fd);
        return 1;
    }
    if ((size_t)st.st_size < sizeof(struct lb_shm)) {
        fprintf(stderr, "stub: shm is %lld bytes, expected at least %zu: layout mismatch\n",
                (long long)st.st_size, sizeof(struct lb_shm));
        close(fd);
        return 1;
    }

    void *p = mmap(NULL, lb_shm_size(), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    int saved = errno;
    close(fd);
    if (p == MAP_FAILED) {
        fprintf(stderr, "stub: mmap: %s\n", strerror(saved));
        return 1;
    }
    struct lb_shm *shm = p;

    if (shm->version != STUB_EXPECT_VERSION) {
        fprintf(stderr, "stub: shm version %u, this stub expects %d: rebuild both sides\n",
                shm->version, STUB_EXPECT_VERSION);
        munmap(p, lb_shm_size());
        return 1;
    }

    /* C5: in locul lui lbctl (C6), o singura scriere atomica in admin_state */
    if (state_slot >= 0) {
        atomic_store_explicit(&shm->backends[state_slot].admin_state, state_value, memory_order_relaxed);
        printf("stub: slot %ld admin_state -> %s\n", state_slot, admin_name(state_value));
        munmap(p, lb_shm_size());
        return 0;
    }

    if (lock_and_die) {
        int rc = lb_shm_lock(shm, NULL, NULL);
        if (rc != 0) {
            return 1;
        }
        fprintf(stderr, "stub: holding the shm lock and dying without unlocking (pid %d)\n",
                (int)getpid());
        _exit(1);   /* fara unlock: ca un crash */
    }

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGHUP);
    if (sigprocmask(SIG_BLOCK, &mask, NULL) == -1) {
        fprintf(stderr, "stub: sigprocmask: %s\n", strerror(errno));
        return 1;
    }
    int sfd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (sfd == -1) {
        fprintf(stderr, "stub: signalfd: %s\n", strerror(errno));
        return 1;
    }

    if (bump_slot >= 0) {
        atomic_fetch_add_explicit(&shm->backends[bump_slot].active_conns, 1, memory_order_relaxed);
        printf("stub: holding one connection on slot %ld\n", bump_slot);
    }

    struct local_copy lc;
    memset(&lc, 0, sizeof lc);
    int last_states[LB_MAX_BACKENDS][2];
    memset(last_states, 0xff, sizeof last_states);
    int ret = 0;

    int draining = 0;
    long long drain_end = 0;
    long long loop_start = now_ms();
    long long next_print = loop_start;
    for (;;) {
        if (rate_slot >= 0) {
            bump_rate(&shm->backends[rate_slot], now_ms() - loop_start);
        }
        if (draining && now_ms() >= drain_end) {
            break;
        }
        if (crash_after >= 0 && elapsed_s(&start) >= crash_after) {
            crash_now();
        }
        if (exit_after >= 0 && elapsed_s(&start) >= exit_after) {
            ret = (int)exit_code;
            break;
        }
        uint64_t gen = atomic_load_explicit(&shm->generation, memory_order_acquire);
        int changed = gen != lc.generation;
        if (changed) {
            int rc = copy_table(shm, &lc);
            if (rc != 0) {
                ret = 1;
                break;
            }
        }
        if (states_changed(shm, &lc, last_states)) {
            changed = 1;
        }
        if (changed || (worker < 0 && now_ms() >= next_print)) {
            next_print = now_ms() + 1000;
            if (worker >= 0) {
                printf("stub[%ld]: ", worker);
            }
            print_table(shm, &lc);
        }

        long long wait = rate_slot >= 0 ? 100 : 1000;
        if (draining && drain_end - now_ms() < wait) {
            wait = drain_end - now_ms();
            if (wait < 0) {
                wait = 0;
            }
        }
        struct pollfd pfd = { .fd = sfd, .events = POLLIN };
        int pr = poll(&pfd, 1, (int)wait);
        if (pr == -1 && errno != EINTR) {
            fprintf(stderr, "stub: poll: %s\n", strerror(errno));
            ret = 1;
            break;
        }
        struct signalfd_siginfo si;
        while (pr > 0 && read(sfd, &si, sizeof si) == (ssize_t)sizeof si) {
            int sig = (int)si.ssi_signo;
            if (sig == SIGHUP) {
                printf("stub[%ld]: SIGHUP ignored (table changes come through generation)\n", worker);
            } else if (sig == SIGTERM && ignore_term) {
                printf("stub[%ld]: SIGTERM ignored (--ignore-term)\n", worker);
            } else if (draining) {
                printf("stub[%ld]: %s, already draining\n", worker, strsignal(sig));
            } else {
                draining = 1;
                drain_end = now_ms() + drain_ms;
                printf("stub[%ld]: %s from pid %u, drain start (%ld ms)\n",
                       worker, strsignal(sig), si.ssi_pid, drain_ms);
            }
            fflush(stdout);
        }
    }
    if (draining) {
        printf("stub[%ld]: drain done, exiting\n", worker);
        fflush(stdout);
    }
    close(sfd);

    if (bump_slot >= 0) {
        atomic_fetch_sub_explicit(&shm->backends[bump_slot].active_conns, 1, memory_order_relaxed);
        printf("stub: released the connection on slot %ld\n", bump_slot);
    }
    munmap(p, lb_shm_size());
    return ret;
}
