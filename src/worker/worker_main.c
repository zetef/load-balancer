/* lb_worker --worker <i> --listen <ip:port> --shm <name>
 *           --connect-timeout <ms> --idle-timeout <ms>      (decision 14) */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/signalfd.h>
#include <unistd.h>

#include "config.h"
#include "lb_loop.h"
#include "net.h"
#include "worker.h"

#define BACKLOG 511

static int usage(const char *prog)
{
    fprintf(stderr, "usage: %s --worker <i> --listen <ip:port> --shm <name>"
                    " --connect-timeout <ms> --idle-timeout <ms>\n", prog);
    return 2;
}

int main(int argc, char **argv)
{
    struct lb_worker w = { .idx = -1, .sfd = -1 };
    struct sockaddr_in listen_addr;
    const char *listen_s = NULL, *shm_name = NULL;
    long v;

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
            w.connect_ms = v;
        } else if (strcmp(opt, "--idle-timeout") == 0 && parse_long(val, 1, 86400000, &v) == 0) {
            w.idle_ms = v;
        } else {
            fprintf(stderr, "lb_worker: bad option %s '%s'\n", opt, val);
            return usage(argv[0]);
        }
    }
    if (w.idx < 0 || listen_s == NULL || shm_name == NULL || w.connect_ms == 0)
        return usage(argv[0]);

    /* the master runs us with SIGTERM/SIGINT blocked: read them from a signalfd */
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    if (sigprocmask(SIG_BLOCK, &mask, NULL) == -1) {
        perror("lb_worker: sigprocmask");
        return 1;
    }
    w.sfd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (w.sfd == -1) {
        perror("lb_worker: signalfd");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);

    w.table.shm = lb_table_attach(shm_name);
    if (w.table.shm == NULL)
        return 1;
    if (lb_worker_refresh(&w) == -1 || w.ops == NULL) {
        fprintf(stderr, "lb_worker: cannot read the backend table\n");
        return 1;
    }

    int lfd = lb_listen_tcp_shared(&listen_addr, BACKLOG);
    if (lfd == -1) {
        fprintf(stderr, "lb_worker[%d]: listen %s: %s\n", w.idx, listen_s, strerror(errno));
        return 1;
    }
    fprintf(stderr, "lb_worker[%d]: pid %d listening on %s\n", w.idx, (int)getpid(), listen_s);

    int rc = lb_loop_run(lfd, &w);
    if (rc == -1)
        perror("lb_worker: loop");
    else
        fprintf(stderr, "lb_worker[%d]: drained, exiting\n", w.idx);
    w.ops->destroy(w.sched);
    close(w.sfd);
    lb_table_detach(w.table.shm);
    return rc == -1 ? 1 : 0;
}
