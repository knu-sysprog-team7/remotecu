#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "session.h"

void rc_session_init(rc_session *s, int fd, uint64_t id, rc_scheduler *scheduler)
{
    memset(s, 0, sizeof *s);
    s->fd = fd;
    s->id = id;
    s->scheduler = scheduler;
    rc_resources_init(&s->resources, RC_MEMORY_QUOTA);
}

int rc_session_open(rc_session *s)
{
    rc_job job;
    if (rc_scheduler_enter(s->scheduler, &job, 0)) return RC_INITIALIZATION_ERROR;
    int status = rc_gpu_open(&s->gpu);
    rc_session_job_done(s, &job);
    return status;
}

void rc_session_job_done(rc_session *s, rc_job *job)
{
    rc_scheduler_leave(s->scheduler, job);
    ++s->jobs;
    s->wait_ns += job->started_ns - job->queued_ns;
    s->run_ns += job->finished_ns - job->started_ns;
}

void rc_session_cleanup(rc_session *s)
{
    rc_job job;
    /* One worker owns the session. No concurrent dispatch can touch its resources. */
    if (rc_scheduler_enter(s->scheduler, &job, 1) == 0) {
        rc_gpu_close(&s->gpu, &s->resources);
        rc_session_job_done(s, &job);
    }
    fprintf(stderr, "[session %" PRIu64 "] closed jobs=%" PRIu64
            " wait_ns=%" PRIu64 " run_ns=%" PRIu64 "\n",
            s->id, s->jobs, s->wait_ns, s->run_ns);
}
