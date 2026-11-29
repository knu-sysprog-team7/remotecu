#ifndef RC_LOCAL_MONITOR_H
#define RC_LOCAL_MONITOR_H
#include <signal.h>
#include <stdint.h>
#include "resource.h"
#include "scheduler.h"
#include "../protocol.h"
/* Local, best-effort, read-only monitoring; never required for GPU correctness. */
int rc_local_monitor_start(rc_scheduler *scheduler, const volatile sig_atomic_t *stopping,
                           unsigned cuda_port, unsigned monitor_port);
void rc_local_monitor_stop(void);
void rc_local_monitor_log_open(void);
void rc_local_monitor_log_close(void);
#ifndef _WIN32
void rc_local_monitor_register(uint64_t id, int fd);
void rc_local_monitor_unregister(uint64_t id);
void rc_local_monitor_request(uint64_t id, uint32_t opcode);
void rc_local_monitor_job(uint64_t id, const char *operation, int status,
                    uint64_t wait_ns, uint64_t run_ns);
void rc_local_monitor_update(uint64_t id, const rc_resources *r,
                       uint64_t jobs, uint64_t wait_ns, uint64_t run_ns);
#else
/* The Win64 CPU fixture has no POSIX monitor or event log. */
#define rc_local_monitor_register(id, fd) ((void)(id), (void)(fd))
#define rc_local_monitor_unregister(id) ((void)(id))
#define rc_local_monitor_request(id, opcode) ((void)(id), (void)(opcode))
#define rc_local_monitor_job(id, operation, status, wait, run) \
    ((void)(id), (void)(operation), (void)(status), (void)(wait), (void)(run))
#define rc_local_monitor_update(id, resources, jobs, wait, run) \
    ((void)(id), (void)(resources), (void)(jobs), (void)(wait), (void)(run))
#endif
void rc_local_monitor_detail(rc_scheduler *scheduler, rc_monitor_detail *detail);
#endif
