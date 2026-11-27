#ifndef RC_MONITOR_PORT_H
#define RC_MONITOR_PORT_H

#include <signal.h>
#include "scheduler.h"

/* Read-only statistics port for rcuda-top. Bound to 127.0.0.1 only: the session list
 * includes client pids and the server has no authentication. Answers OP_STATS and OP_EVENTS only and
 * never creates a session or touches the GPU. */
int rc_monitor_start(unsigned short port, rc_scheduler *scheduler,
                     const volatile sig_atomic_t *stopping);
void rc_monitor_stop(void);

#endif
