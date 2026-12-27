/* lb master: lb [--check] [--worker-bin <path>] [--worker-extra "<args>"]
 *              [--fd-audit | --fd-audit-leak] [--stop-timeout <ms>]
 *              [--dummy-thread before|after] [--hc-verbose] [config]
 * SIGINT/SIGTERM = stop, SIGHUP = reload the config, SIGCHLD = reap and respawn.
 * Signals are blocked first and read through a signalfd in an epoll loop (C4).
 * Health checks (C5): a timerfd in the same loop produces jobs for the K pool threads.
 * Admin socket (C6): lbctl clients are served from the same loop, never blocking it. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include "admin.h"
#include "config.h"
#include "health.h"
#include "reload.h"
#include "shm.h"
#include "supervisor.h"

/* mai mare decat drain-ul workerului (5 s) */
#define STOP_DEADLINE_MS 10000

struct master {
    struct lb_supervisor *sup;
    const char           *path;
    struct lb_config     *cfg;
    struct lb_shm        *shm;
    int                   tfd;
    struct lb_hc         *hc;
    int                   hfd;
    long                  stop_ms;
    int                   stopping;
    int                   fatal;
    int64_t               stop_start_ms;
};

static void print_config(const struct lb_config *cfg)
{
    char ip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &cfg->listen.sin_addr, ip, sizeof ip);
    printf("listen %s:%u, %d workers, %d backends\n",
           ip, ntohs(cfg->listen.sin_port), cfg->workers, cfg->n_backends);
    for (int i = 0; i < cfg->n_backends; i++) {
        const struct lb_config_backend *b = &cfg->backends[i];
        inet_ntop(AF_INET, &b->addr.sin_addr, ip, sizeof ip);
        printf("  backend %s %s:%u weight %u\n",
               b->name, ip, ntohs(b->addr.sin_port), b->weight);
    }
    fflush(stdout);
}

/* inainte de orice thread */
static int setup_signals(sigset_t *orig)
{
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGHUP);
    sigaddset(&mask, SIGCHLD);
    int rc = pthread_sigmask(SIG_BLOCK, &mask, orig);
    if (rc != 0) {
        errno = rc;
        return -1;
    }

    struct sigaction ign;
    memset(&ign, 0, sizeof ign);
    ign.sa_handler = SIG_IGN;
    sigemptyset(&ign.sa_mask);
    if (sigaction(SIGPIPE, &ign, NULL) == -1) {
        return -1;
    }
    return signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
}

enum { LOOP_CONTINUE, LOOP_FATAL };

/* timer periodic: un tick de producator la fiecare interval_ms */
static int arm_hc_timer(int hfd, long interval_ms)
{
    struct itimerspec its;
    its.it_value.tv_sec = interval_ms / 1000;
    its.it_value.tv_nsec = (interval_ms % 1000) * 1000000L;
    its.it_interval = its.it_value;
    return timerfd_settime(hfd, 0, &its, NULL);
}

/* SIGHUP si lbctl reload; 0 = aplicat, 1 = respins, -1 = fatal */
static int do_reload(void *arg, char *err, size_t errlen)
{
    struct master *m = arg;
    if (m->stopping) {
        snprintf(err, errlen, "master is stopping");
        return 1;
    }
    /* table_mutex: un rezultat de check nu se scrie in mijlocul reload-ului */
    lb_hc_lock(m->hc);
    int rc = lb_reload(m->path, m->cfg, m->shm, err, errlen);
    int saved = errno;
    int rearm = rc == 0 && lb_hc_sync(m->hc, m->cfg);
    lb_hc_unlock(m->hc);
    if (rc == -1) {
        snprintf(err, errlen, "cannot update shm: %s", strerror(saved));
    } else if (rearm && arm_hc_timer(m->hfd, m->cfg->hc_interval_ms) == -1) {
        snprintf(err, errlen, "timerfd_settime: %s", strerror(errno));
        rc = -1;
    }
    if (rc == -1) {
        fprintf(stderr, "lb: fatal: %s\n", err);
        m->fatal = 1;
    }
    return rc;
}

static int start_stop(struct master *m, int sig, uint32_t from)
{
    if (m->stopping) {
        fprintf(stderr, "lb: second %s from pid %u, not waiting any more\n", strsignal(sig), from);
        supervisor_kill_all(m->sup, "second stop signal");
        return 0;
    }
    m->stopping = 1;
    m->stop_start_ms = lb_now_ms();
    int n = supervisor_begin_stop(m->sup);

    struct itimerspec its;
    memset(&its, 0, sizeof its);
    its.it_value.tv_sec = m->stop_ms / 1000;
    its.it_value.tv_nsec = (m->stop_ms % 1000) * 1000000L;
    if (timerfd_settime(m->tfd, 0, &its, NULL) == -1) {
        fprintf(stderr, "lb: timerfd_settime: %s\n", strerror(errno));
        return -1;
    }
    fprintf(stderr, "lb: %s from pid %u, stopping: %d workers draining, deadline %ld ms\n",
            strsignal(sig), from, n, m->stop_ms);
    return 0;
}

static int handle_signals(int sfd, struct master *m)
{
    for (;;) {
        struct signalfd_siginfo si;
        ssize_t n = read(sfd, &si, sizeof si);
        if (n == -1) {
            if (errno == EAGAIN) {
                return LOOP_CONTINUE;
            }
            if (errno == EINTR) {
                continue;
            }
            fprintf(stderr, "lb: read signalfd: %s\n", strerror(errno));
            return LOOP_FATAL;
        }
        if (n != (ssize_t)sizeof si) {
            fprintf(stderr, "lb: read signalfd: short read %zd\n", n);
            return LOOP_FATAL;
        }

        switch (si.ssi_signo) {
        case SIGCHLD:
            supervisor_reap(m->sup);
            break;
        case SIGHUP:
            if (m->stopping) {
                fprintf(stderr, "lb: SIGHUP from pid %u ignored, stopping\n", si.ssi_pid);
                break;
            }
            fprintf(stderr, "lb: SIGHUP from pid %u, reloading %s\n", si.ssi_pid, m->path);
            {
                char err[LB_CONFIG_ERR_LEN];
                if (do_reload(m, err, sizeof err) == -1) {
                    return LOOP_FATAL;
                }
            }
            break;
        case SIGTERM:
        case SIGINT:
            if (start_stop(m, (int)si.ssi_signo, si.ssi_pid) == -1) {
                return LOOP_FATAL;
            }
            break;
        default:
            break;
        }
    }
}

static void handle_hc_timer(struct master *m)
{
    uint64_t expirations;
    if (read(m->hfd, &expirations, sizeof expirations) != (ssize_t)sizeof expirations) {
        return;
    }
    lb_hc_tick(m->hc);
}

static void handle_deadline(struct master *m)
{
    uint64_t expirations;
    if (read(m->tfd, &expirations, sizeof expirations) != (ssize_t)sizeof expirations) {
        return;
    }
    fprintf(stderr, "lb: stop deadline of %ld ms reached\n", m->stop_ms);
    supervisor_kill_all(m->sup, "stop deadline");
}

/* -1 = fara limita */
static long min_timeout(long a, long b)
{
    if (a < 0 || b < 0) {
        return a < 0 ? b : a;
    }
    return a < b ? a : b;
}

/* C4 pasul 5: experiment */
enum { DUMMY_NONE, DUMMY_BEFORE, DUMMY_AFTER };

static void *dummy_main(void *arg)
{
    (void)arg;
    for (;;) {
        sleep(1);
    }
    return NULL;
}

static int start_dummy_thread(void)
{
    pthread_t t;
    int rc = pthread_create(&t, NULL, dummy_main, NULL);
    if (rc == 0) {
        rc = pthread_detach(t);
    }
    if (rc != 0) {
        fprintf(stderr, "lb: dummy thread: %s\n", strerror(rc));
        return -1;
    }
    return 0;
}

static int dummy_mode(int argc, char **argv)
{
    for (int i = 1; i + 1 < argc; i++) {
        if (strcmp(argv[i], "--dummy-thread") == 0) {
            if (strcmp(argv[i + 1], "before") == 0) {
                return DUMMY_BEFORE;
            }
            if (strcmp(argv[i + 1], "after") == 0) {
                return DUMMY_AFTER;
            }
        }
    }
    return DUMMY_NONE;
}

/* stub_worker din directorul lui lb */
static int default_worker_bin(char *out, size_t len)
{
    char self[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
    if (n == -1) {
        return -1;
    }
    self[n] = '\0';
    char *slash = strrchr(self, '/');
    if (slash != NULL) {
        *slash = '\0';
    }
    int w = snprintf(out, len, "%s/stub_worker", self);
    return (w < 0 || (size_t)w >= len) ? -1 : 0;
}

/* C3 pasul 5: leak = 1 deschide socketul fara CLOEXEC */
static int open_audit_fds(const char *cfg_path, int leak, int fds[3])
{
    fds[0] = open(cfg_path, O_RDONLY | O_CLOEXEC);
    fds[1] = socket(AF_UNIX, SOCK_STREAM | (leak ? 0 : SOCK_CLOEXEC), 0);
    fds[2] = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
    for (int i = 0; i < 3; i++) {
        if (fds[i] == -1) {
            fprintf(stderr, "lb: fd audit: %s\n", strerror(errno));
            return -1;
        }
    }
    fprintf(stderr, "lb: fd audit: config fd %d, unix socket fd %d%s, timerfd fd %d\n",
            fds[0], fds[1], leak ? " (NO CLOEXEC, leaks into workers)" : "", fds[2]);
    return 0;
}

static void usage(const char *prog)
{
    fprintf(stderr, "usage: %s [--check] [--worker-bin <path>] [--worker-extra \"<args>\"]\n"
                    "          [--fd-audit | --fd-audit-leak] [--stop-timeout <ms>]\n"
                    "          [--dummy-thread before|after] [--hc-verbose] [config]\n", prog);
    exit(2);
}

int main(int argc, char **argv)
{
    int dummy = dummy_mode(argc, argv);
    if (dummy == DUMMY_BEFORE) {
        fprintf(stderr, "lb: WRONG ORDER (C4 step 5): dummy thread created before blocking signals\n");
        if (start_dummy_thread() == -1) {
            return EXIT_FAILURE;
        }
    }

    sigset_t orig;
    int sfd = setup_signals(&orig);
    if (sfd == -1) {
        fprintf(stderr, "lb: signal setup: %s\n", strerror(errno));
        return EXIT_FAILURE;
    }
    if (dummy == DUMMY_AFTER && start_dummy_thread() == -1) {
        return EXIT_FAILURE;
    }

    int check_only = 0;
    int fd_audit = 0;   /* 1 = cu CLOEXEC, 2 = cu un fd scapat */
    const char *path = "conf/lb.conf.example";
    const char *worker_bin = NULL;
    const char *worker_extra = NULL;
    long stop_ms = STOP_DEADLINE_MS;
    int hc_verbose = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--check") == 0) {
            check_only = 1;
        } else if (strcmp(argv[i], "--worker-bin") == 0 && i + 1 < argc) {
            worker_bin = argv[++i];
        } else if (strcmp(argv[i], "--worker-extra") == 0 && i + 1 < argc) {
            worker_extra = argv[++i];
        } else if (strcmp(argv[i], "--fd-audit") == 0) {
            fd_audit = 1;
        } else if (strcmp(argv[i], "--fd-audit-leak") == 0) {
            fd_audit = 2;
        } else if (strcmp(argv[i], "--stop-timeout") == 0 && i + 1 < argc) {
            if (parse_long(argv[++i], 1, 600000, &stop_ms) == -1) {
                fprintf(stderr, "lb: --stop-timeout needs 1..600000 ms\n");
                usage(argv[0]);
            }
        } else if (strcmp(argv[i], "--dummy-thread") == 0 && i + 1 < argc) {
            i++;
        } else if (strcmp(argv[i], "--hc-verbose") == 0) {
            hc_verbose = 1;
        } else if (argv[i][0] == '-') {
            usage(argv[0]);
        } else {
            path = argv[i];
        }
    }

    struct lb_config cfg;
    char err[LB_CONFIG_ERR_LEN];
    if (lb_config_load(path, &cfg, err, sizeof err) == -1) {
        fprintf(stderr, "%s\n", err);
        return EXIT_FAILURE;
    }
    print_config(&cfg);
    if (check_only) {
        return EXIT_SUCCESS;
    }

    char bin[PATH_MAX];
    if (worker_bin == NULL) {
        if (default_worker_bin(bin, sizeof bin) == -1) {
            fprintf(stderr, "lb: cannot find the worker program next to lb\n");
            return EXIT_FAILURE;
        }
    } else {
        snprintf(bin, sizeof bin, "%s", worker_bin);
    }
    if (access(bin, X_OK) == -1) {
        fprintf(stderr, "lb: worker program %s: %s\n", bin, strerror(errno));
        return EXIT_FAILURE;
    }

    int ep = epoll_create1(EPOLL_CLOEXEC);
    if (ep == -1) {
        fprintf(stderr, "lb: epoll_create1: %s\n", strerror(errno));
        return EXIT_FAILURE;
    }
    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (tfd == -1) {
        fprintf(stderr, "lb: timerfd_create: %s\n", strerror(errno));
        return EXIT_FAILURE;
    }
    int hfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (hfd == -1) {
        fprintf(stderr, "lb: timerfd_create: %s\n", strerror(errno));
        return EXIT_FAILURE;
    }
    struct epoll_event ev = { .events = EPOLLIN, .data.fd = sfd };
    struct epoll_event tev = { .events = EPOLLIN, .data.fd = tfd };
    struct epoll_event hev = { .events = EPOLLIN, .data.fd = hfd };
    if (epoll_ctl(ep, EPOLL_CTL_ADD, sfd, &ev) == -1 ||
        epoll_ctl(ep, EPOLL_CTL_ADD, tfd, &tev) == -1 ||
        epoll_ctl(ep, EPOLL_CTL_ADD, hfd, &hev) == -1) {
        fprintf(stderr, "lb: epoll_ctl: %s\n", strerror(errno));
        return EXIT_FAILURE;
    }

    int audit_fds[3] = { -1, -1, -1 };
    if (fd_audit && open_audit_fds(path, fd_audit == 2, audit_fds) == -1) {
        return EXIT_FAILURE;
    }

    /* inainte de shm: al doilea master se opreste aici, fara sa strice regiunea primului */
    static struct lb_admin admin;
    if (lb_admin_open(&admin, cfg.admin_socket) == -1) {
        return EXIT_FAILURE;
    }

    struct lb_shm *shm = lb_shm_create(LB_SHM_NAME, &cfg);
    if (shm == NULL) {
        fprintf(stderr, "lb: cannot create shm %s: %s\n", LB_SHM_NAME, strerror(errno));
        lb_admin_close(&admin);
        return EXIT_FAILURE;
    }
    printf("lb: shm %s ready, %zu bytes, generation %llu (pid %d)\n",
           LB_SHM_NAME, lb_shm_size(),
           (unsigned long long)atomic_load(&shm->generation), (int)getpid());
    fflush(stdout);

    /* dupa setup_signals: threadurile pool-ului mostenesc masca blocata */
    static struct lb_hc hc;
    if (lb_hc_start(&hc, shm, &cfg, hc_verbose) == -1) {
        fprintf(stderr, "lb: health checker: %s\n", strerror(errno));
        lb_shm_destroy(shm, LB_SHM_NAME);
        lb_admin_close(&admin);
        return EXIT_FAILURE;
    }
    if (arm_hc_timer(hfd, cfg.hc_interval_ms) == -1) {
        fprintf(stderr, "lb: timerfd_settime: %s\n", strerror(errno));
        lb_hc_stop(&hc);
        lb_shm_destroy(shm, LB_SHM_NAME);
        lb_admin_close(&admin);
        return EXIT_FAILURE;
    }

    static struct lb_supervisor sup;
    int status = EXIT_SUCCESS;
    if (supervisor_init(&sup, &cfg, bin, LB_SHM_NAME, worker_extra, shm, &orig) == -1) {
        lb_hc_stop(&hc);
        lb_shm_destroy(shm, LB_SHM_NAME);
        lb_admin_close(&admin);
        return EXIT_FAILURE;
    }
    fflush(stdout);
    supervisor_start_all(&sup);

    struct master m = {
        .sup = &sup, .path = path, .cfg = &cfg, .shm = shm,
        .tfd = tfd, .hc = &hc, .hfd = hfd, .stop_ms = stop_ms, .stopping = 0,
    };
    struct lb_admin_ctx actx = { .shm = shm, .sup = &sup, .reload = do_reload, .reload_arg = &m };
    if (lb_admin_start(&admin, ep, &actx) == -1) {
        fprintf(stderr, "lb: admin socket: epoll_ctl: %s\n", strerror(errno));
        m.fatal = 1;
    } else {
        fprintf(stderr, "lb: admin socket %s ready\n", admin.path);
    }
    while (!m.fatal && !(m.stopping && supervisor_running(&sup) == 0)) {
        long timeout = min_timeout(supervisor_next_timeout_ms(&sup), lb_admin_next_timeout_ms(&admin));
        struct epoll_event evs[16];
        int n = epoll_wait(ep, evs, 16, timeout > INT_MAX ? INT_MAX : (int)timeout);
        if (n == -1) {
            if (errno == EINTR) {
                continue;
            }
            fprintf(stderr, "lb: epoll_wait: %s\n", strerror(errno));
            m.fatal = 1;
            break;
        }
        for (int i = 0; i < n; i++) {
            if (evs[i].data.fd == sfd) {
                if (handle_signals(sfd, &m) == LOOP_FATAL) {
                    m.fatal = 1;
                }
            } else if (evs[i].data.fd == tfd) {
                handle_deadline(&m);
            } else if (evs[i].data.fd == hfd) {
                handle_hc_timer(&m);
            } else {
                lb_admin_event(&admin, evs[i].data.fd);
            }
        }
        if (m.fatal) {
            break;
        }

        lb_admin_tick(&admin);
        supervisor_tick(&sup);
        if (!m.stopping && supervisor_all_gave_up(&sup)) {
            fprintf(stderr, "lb: every worker slot is in a crash loop, exiting\n");
            m.fatal = 1;
        }
    }
    if (m.fatal) {
        status = EXIT_FAILURE;
    } else {
        fprintf(stderr, "lb: all workers stopped in %lld ms\n",
                (long long)(lb_now_ms() - m.stop_start_ms));
    }

    supervisor_stop_all(&sup, stop_ms);

    int64_t hc_start = lb_now_ms();
    lb_hc_stop(&hc);
    fprintf(stderr, "lb: hc: %d threads joined in %lld ms\n",
            LB_HC_THREADS, (long long)(lb_now_ms() - hc_start));

    close(ep);
    close(hfd);
    close(tfd);
    close(sfd);
    for (int i = 0; i < 3; i++) {
        if (audit_fds[i] != -1) {
            close(audit_fds[i]);
        }
    }
    if (lb_shm_destroy(shm, LB_SHM_NAME) == -1) {
        fprintf(stderr, "lb: shm cleanup: %s\n", strerror(errno));
        status = EXIT_FAILURE;
    }
    /* ultimul: cat timp calea exista, un master nou nu porneste peste noi */
    lb_admin_close(&admin);
    printf("lb: shm %s removed, bye\n", LB_SHM_NAME);
    return status;
}
