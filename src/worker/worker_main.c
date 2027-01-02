/* lb_worker --worker <i> --listen <ip:port> --shm <name>
 *           --connect-timeout <ms> --idle-timeout <ms>      (decision 14)
 *           [--log-level error|warn|info|debug]             (decision 18) */
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include "config.h"
#include "lb_loop.h"
#include "log.h"
#include "net.h"
#include "worker.h"

#define BACKLOG 4096     /* the kernel lowers it to somaxconn */

static int usage(const char *prog)
{
    fprintf(stderr, "usage: %s --worker <i> --listen <ip:port> --shm <name>"
                    " --connect-timeout <ms> --idle-timeout <ms>"
                    " [--log-level error|warn|info|debug]\n", prog);
    return 2;
}

/* 2 fds per pair, a few kept for the listener, epoll, signalfd, timerfd, log */
static int max_pairs(void)
{
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == -1)
        return -1;
    rl.rlim_cur = rl.rlim_max;
    if (setrlimit(RLIMIT_NOFILE, &rl) == -1)
        return -1;
    return rl.rlim_max > INT_MAX ? INT_MAX / 2 : ((int)rl.rlim_max - 16) / 2;
}

int main(int argc, char **argv)
{
    struct lb_worker w = { .idx = -1, .sfd = -1, .tfd = -1 };
    struct sockaddr_in listen_addr;
    const char *listen_s = NULL, *shm_name = NULL;
    enum lb_log_level level = LB_LOG_INFO;
    long v;

    lb_log_init(level, "worker");

    for (int i = 1; i < argc; i++) {
        if (i + 1 >= argc)
            return usage(argv[0]);
        const char *opt = argv[i], *val = argv[++i];
        if (strcmp(opt, "--worker") == 0 && parse_long(val, 0, LB_MAX_WORKERS - 1, &v) == 0) {
            w.idx = (int)v;
        } else if (strcmp(opt, "--listen") == 0 && parse_ip_port(val, &listen_addr) == 0) {
            listen_s = val;
        } else if (strcmp(opt, "--shm") == 0) {
            shm_name = val;
        } else if (strcmp(opt, "--connect-timeout") == 0 && parse_long(val, 1, 600000, &v) == 0) {
            w.connectq.ms = v;
        } else if (strcmp(opt, "--idle-timeout") == 0 && parse_long(val, 1, 86400000, &v) == 0) {
            w.idleq.ms = v;
        } else if (strcmp(opt, "--log-level") == 0 && lb_log_parse_level(val, &level) == 0) {
            continue;
        } else {
            lb_log(LB_LOG_ERROR, "bad option %s '%s'", opt, val);
            return usage(argv[0]);
        }
    }
    if (w.idx < 0 || listen_s == NULL || shm_name == NULL
        || w.connectq.ms == 0 || w.idleq.ms == 0)
        return usage(argv[0]);

    char role[20];
    snprintf(role, sizeof role, "worker%d", w.idx);
    lb_log_init(level, role);

    /* block before signalfd, else the default action kills us */
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGHUP);
    if (sigprocmask(SIG_BLOCK, &mask, NULL) == -1) {
        lb_log(LB_LOG_ERROR, "sigprocmask: %s", strerror(errno));
        return 1;
    }
    w.sfd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (w.sfd == -1) {
        lb_log(LB_LOG_ERROR, "signalfd: %s", strerror(errno));
        return 1;
    }
    /* MONOTONIC: changing the date must not fire the timeouts */
    w.tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (w.tfd == -1) {
        lb_log(LB_LOG_ERROR, "timerfd_create: %s", strerror(errno));
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);

    w.table.shm = lb_table_attach(shm_name);
    if (w.table.shm == NULL)
        return 1;
    if (lb_worker_refresh(&w) == -1 || w.ops == NULL) {
        lb_log(LB_LOG_ERROR, "cannot read the backend table");
        return 1;
    }

    w.max_pairs = max_pairs();
    if (w.max_pairs < 1) {
        lb_log(LB_LOG_ERROR, "RLIMIT_NOFILE is too small");
        return 1;
    }

    int lfd = lb_listen_tcp_shared(&listen_addr, BACKLOG);
    if (lfd == -1) {
        lb_log(LB_LOG_ERROR, "listen %s: %s", listen_s, strerror(errno));
        return 1;
    }
    lb_log(LB_LOG_INFO, "listening on %s, at most %d connections",
           listen_s, w.max_pairs);

    int rc = lb_loop_run(lfd, &w);
    if (rc == -1)
        lb_log(LB_LOG_ERROR, "loop: %s", strerror(errno));
    else
        lb_log(LB_LOG_INFO, "drained, exiting");
    w.ops->destroy(w.sched);
    close(w.sfd);
    close(w.tfd);
    lb_table_detach(w.table.shm);
    return rc == -1 ? 1 : 0;
}
