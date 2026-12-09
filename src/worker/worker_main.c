/* lb_worker --listen <ip:port> --backend <ip:port> */
#include <signal.h>
#include <stdio.h>
#include <string.h>

#include "config.h"
#include "lb_loop.h"
#include "net.h"

#define BACKLOG 511

static int usage(const char *prog)
{
    fprintf(stderr, "usage: %s --listen <ip:port> --backend <ip:port>\n", prog);
    return 2;
}

int main(int argc, char **argv)
{
    struct sockaddr_in listen_addr, backend;
    const char *listen_s = NULL, *backend_s = NULL;

    for (int i = 1; i < argc; i++) {
        if (i + 1 >= argc)
            return usage(argv[0]);
        if (strcmp(argv[i], "--listen") == 0) {
            if (parse_ip_port(argv[++i], &listen_addr) != 0) {
                fprintf(stderr, "lb_worker: bad --listen '%s'\n", argv[i]);
                return 2;
            }
            listen_s = argv[i];
        } else if (strcmp(argv[i], "--backend") == 0) {
            if (parse_ip_port(argv[++i], &backend) != 0) {
                fprintf(stderr, "lb_worker: bad --backend '%s'\n", argv[i]);
                return 2;
            }
            backend_s = argv[i];
        } else {
            return usage(argv[0]);
        }
    }
    if (listen_s == NULL || backend_s == NULL)
        return usage(argv[0]);

    signal(SIGPIPE, SIG_IGN);

    int lfd = lb_listen_tcp(&listen_addr, BACKLOG);
    if (lfd == -1) {
        perror("lb_worker: listen");
        return 1;
    }
    fprintf(stderr, "lb_worker: listening on %s, backend %s\n", listen_s, backend_s);

    lb_loop_run(lfd, &backend);
    perror("lb_worker: loop");
    return 1;
}
