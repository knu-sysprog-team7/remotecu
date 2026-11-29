#ifndef RC_CONNECTION_H
#define RC_CONNECTION_H

#include <signal.h>
#include "scheduler.h"

int rc_connection_run(unsigned short port, rc_scheduler *scheduler,
                      const volatile sig_atomic_t *stopping);
/* Runs one already accepted socket. Also used by socketpair integration tests. */
void rc_connection_serve(int fd, uint64_t id, rc_scheduler *scheduler);

#endif
