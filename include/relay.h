#ifndef LB_RELAY_H
#define LB_RELAY_H

#include <stdint.h>
#include <netinet/in.h>

/* epoll_data.ptr of a relayed fd is a struct lb_endpoint * */
struct lb_pair;
struct lb_endpoint;

struct lb_worker;

/* Picks a backend, connects and registers both fds. Closes cfd on failure. */
struct lb_pair *lb_pair_open(int ep, int cfd, struct lb_worker *w,
                             const struct sockaddr_in *client);

void lb_relay_on_event(struct lb_endpoint *e, uint32_t events);

int lb_relay_live(void);
void lb_relay_close_all(void);

/* Frees the pairs closed in the last batch. */
void lb_relay_reap(void);

#endif
