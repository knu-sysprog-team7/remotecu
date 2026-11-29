#ifndef RC_SESSION_H
#define RC_SESSION_H

#include "gpu.h"
#include "scheduler.h"

typedef struct rc_session {
    int fd;
    uint64_t id;
    int greeted, failed;
    rc_resources resources;
    rc_gpu gpu;
    rc_scheduler *scheduler;
    uint64_t jobs, wait_ns, run_ns;
    /* Monitor view. Written under the session list mutex (session.c), read by OP_STATS. */
    struct rc_session *next;
    int listed;
    uint32_t pid, state;
    uint64_t used, nallocs;      /* copies of resources.used/nallocs taken after each job */
    uint64_t active_since_ns;  /* scheduler start of the running job */
    uint64_t peak_used, peak_allocs; /* largest values seen, reported for CLOSED sessions */
} rc_session;

void rc_session_init(rc_session *s, int fd, uint64_t id, rc_scheduler *scheduler);
/* Adds the session to the server-wide list shown by the monitor port. */
int rc_session_open(rc_session *s);
/* Removes it from the list again. */
void rc_session_cleanup(rc_session *s);
/* rc_scheduler_enter/leave plus WAIT/RUN/IDLE state and statistics for the monitor. */
int rc_session_job_begin(rc_session *s, rc_job *job, int cleanup);
void rc_session_job_done(rc_session *s, rc_job *job);
void rc_session_set_pid(rc_session *s, uint32_t pid);
/* Copies up to max sessions into out: open ones first, then sessions closed in the
 * last RC_CLOSED_KEEP_NS with their final values. Returns the number copied. */
#define RC_CLOSED_KEEP_NS 5000000000ULL
#define RC_CLOSED_KEEP 16
#define RC_STATS_MAX (RC_MAX_CLIENTS + RC_CLOSED_KEEP)
uint32_t rc_session_snapshot(rc_session_stat *out, uint32_t max, uint32_t *queue_len);
/* Local monitor can include the active job in its busy-time sample. */
uint32_t rc_session_sample(rc_session_stat *out, uint64_t *busy_ns, uint32_t max,
                           uint32_t *queue_len, uint64_t *sample_ns);
/* Event log for the monitor: connect (at HELLO), close (in cleanup) and failed requests. */
#define RC_EVENT_KEEP 256
void rc_session_error(rc_session *s, uint32_t op, int status, uint64_t size);
/* Copies events newer than since (oldest first, at most max) and fills hdr. */
uint32_t rc_session_events(uint64_t since, rc_event *out, uint32_t max, rc_events_hdr *hdr);

#endif
