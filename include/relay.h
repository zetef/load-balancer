#ifndef LB_RELAY_H
#define LB_RELAY_H

#include <stdint.h>
#include <netinet/in.h>

/* epoll_data.ptr of a relayed fd is a struct lb_endpoint * */
struct lb_pair;
struct lb_endpoint;

struct lb_worker;

/* Picks a backend and starts the connect. Takes cfd, closes it on failure. */
struct lb_pair *lb_pair_open(int ep, int cfd, struct lb_worker *w,
                             const struct sockaddr_in *client);

void lb_relay_on_event(struct lb_endpoint *e, uint32_t events);

/* Handles the timeouts passed at w->now and the backends disabled meanwhile.
 * Call it after the event batch: a
 * pair closed or moved here can still have an event waiting in it. */
void lb_relay_expire(struct lb_worker *w);

/* Next moment lb_relay_expire has work, -1 = none. */
int64_t lb_relay_next_deadline(const struct lb_worker *w);

int lb_relay_live(void);
void lb_relay_close_all(void);

/* Frees the pairs closed in the last batch. */
void lb_relay_reap(void);

#endif
