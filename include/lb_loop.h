#ifndef LB_LOOP_H
#define LB_LOOP_H

#include <netinet/in.h>

/* Worker event loop (Controller in MVCS): one epoll instance, a listening fd
 * and the connections accepted from it. Sets lfd non-blocking.
 * backend == NULL -> echo, else relay. Returns -1 on a fatal error. */
int lb_loop_run(int lfd, const struct sockaddr_in *backend);

#endif
