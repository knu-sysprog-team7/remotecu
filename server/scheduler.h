#ifndef RC_SCHEDULER_H
#define RC_SCHEDULER_H

#include <pthread.h>
#include <stdint.h>

enum rc_job_state { RC_JOB_WAITING, RC_JOB_RUNNING, RC_JOB_DONE, RC_JOB_CANCELLED };
typedef struct rc_job {
    struct rc_job *next;
    enum rc_job_state state;
    uint64_t queued_ns, started_ns, finished_ns;
    uint64_t owner_id;
} rc_job;
typedef struct {
    pthread_mutex_t mutex;
    pthread_cond_t changed;
    rc_job *head, *tail, *active;
    int stopping;
} rc_scheduler;

int rc_scheduler_init(rc_scheduler *s);
/* Stack-owned job stays alive until leave. Cleanup jobs remain allowed during shutdown. */
int rc_scheduler_enter(rc_scheduler *s, rc_job *job, int cleanup);
int rc_scheduler_enter_for(rc_scheduler *s, rc_job *job, int cleanup, uint64_t owner_id);
void rc_scheduler_leave(rc_scheduler *s, rc_job *job);
void rc_scheduler_stop(rc_scheduler *s);
void rc_scheduler_destroy(rc_scheduler *s);

#endif
