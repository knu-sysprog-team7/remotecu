#ifndef RC_SESSION_H
#define RC_SESSION_H

#include "gpu.h"
#include "scheduler.h"

typedef struct {
    int fd;
    uint64_t id;
    int greeted, failed;
    rc_resources resources;
    rc_gpu gpu;
    rc_scheduler *scheduler;
    uint64_t jobs, wait_ns, run_ns;
} rc_session;

void rc_session_init(rc_session *s, int fd, uint64_t id, rc_scheduler *scheduler);
int rc_session_open(rc_session *s);
void rc_session_cleanup(rc_session *s);
void rc_session_job_done(rc_session *s, rc_job *job);

#endif
