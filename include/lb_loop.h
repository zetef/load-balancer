#ifndef LB_LOOP_H
#define LB_LOOP_H

struct lb_worker;

/* Worker event loop (Controller in MVCS): one epoll instance, a listening fd
 * and the connections accepted from it. Sets lfd non-blocking.
 * w == NULL -> echo, else relay. 0 after a drain, -1 on a fatal error. */
int lb_loop_run(int lfd, struct lb_worker *w);

#endif
