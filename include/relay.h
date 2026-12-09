#ifndef LB_RELAY_H
#define LB_RELAY_H

#include <stdint.h>
#include <netinet/in.h>

/* epoll_data.ptr of a relayed fd is a struct lb_endpoint * */
struct lb_pair;
struct lb_endpoint;

/* Connects to backend and registers both fds. Closes cfd on failure. */
struct lb_pair *lb_pair_open(int ep, int cfd, const struct sockaddr_in *backend);

void lb_relay_on_event(struct lb_endpoint *e, uint32_t events);

/* Frees the pairs closed in the last batch. */
void lb_relay_reap(void);

#endif
