#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "session.h"
#include "local_monitor.h"

/* All sessions that are open, for the monitor port. Session threads change the
 * monitor fields below only while holding this mutex, so a snapshot never sees
 * half-updated values. The mutex is never held across GPU work or socket I/O. */
static pthread_mutex_t list_mutex = PTHREAD_MUTEX_INITIALIZER;
static rc_session *list_head;
/* Final values of recently closed sessions (ring buffer, same mutex). */
static struct { rc_session_stat stat; uint64_t closed_ns; } closed[RC_CLOSED_KEEP];
static unsigned closed_next;
/* Event log (ring buffer, same mutex). events[seq % RC_EVENT_KEEP] holds event seq. */
static rc_event events[RC_EVENT_KEEP];
static uint64_t last_seq;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static uint64_t wall_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* Caller holds list_mutex. */
static rc_event *push_event(const rc_session *s, uint32_t kind)
{
    rc_event *e = &events[++last_seq % RC_EVENT_KEEP];
    memset(e, 0, sizeof *e);
    e->seq = last_seq;
    e->time_ns = wall_ns();
    e->session = s->id;
    e->kind = kind;
    e->pid = s->pid;
    return e;
}

/* Caller holds list_mutex. */
static void fill_stat(rc_session_stat *o, const rc_session *s, uint32_t state)
{
    o->id = s->id;
    o->pid = s->pid;
    o->state = state;
    /* A closed session has freed everything; report what it used at most instead of 0. */
    o->used = state == RC_STATE_CLOSED ? s->peak_used : s->used;
    o->quota = s->resources.quota;
    o->nallocs = state == RC_STATE_CLOSED ? s->peak_allocs : s->nallocs;
    o->jobs = s->jobs;
    o->wait_ns = s->wait_ns;
    o->run_ns = s->run_ns;
}

void rc_session_init(rc_session *s, int fd, uint64_t id, rc_scheduler *scheduler)
{
    memset(s, 0, sizeof *s);
    s->fd = fd;
    s->id = id;
    s->scheduler = scheduler;
    s->state = RC_STATE_IDLE;
    rc_resources_init(&s->resources, RC_MEMORY_QUOTA);
}

static void set_state(rc_session *s, uint32_t state)
{
    pthread_mutex_lock(&list_mutex);
    s->state = state;
    pthread_mutex_unlock(&list_mutex);
}

int rc_session_job_begin(rc_session *s, rc_job *job, int cleanup)
{
    set_state(s, RC_STATE_WAIT);
    int result = rc_scheduler_enter_for(s->scheduler, job, cleanup, s->id);
    pthread_mutex_lock(&list_mutex);
    s->state = result ? RC_STATE_IDLE : RC_STATE_RUN;
    s->active_since_ns = result ? 0 : job->started_ns;
    pthread_mutex_unlock(&list_mutex);
    return result;
}

int rc_session_open(rc_session *s)
{
    pthread_mutex_lock(&list_mutex);
    s->next = list_head;
    list_head = s;
    s->listed = 1;
    pthread_mutex_unlock(&list_mutex);

    rc_job job;
    if (rc_session_job_begin(s, &job, 0)) return RC_INITIALIZATION_ERROR;
    int status = rc_gpu_open(&s->gpu);
    rc_session_job_done(s, &job);
    rc_local_monitor_job(s->id, "CONTEXT_OPEN", status,
                         job.started_ns - job.queued_ns, job.finished_ns - job.started_ns);
    return status;
}

void rc_session_job_done(rc_session *s, rc_job *job)
{
    pthread_mutex_lock(&list_mutex);
    /* Publish the finished time before a snapshot can observe the state change.
     * Scheduler code never acquires list_mutex while holding its mutex. */
    rc_scheduler_leave(s->scheduler, job);
    s->state = RC_STATE_IDLE;
    s->active_since_ns = 0;
    ++s->jobs;
    s->wait_ns += job->started_ns - job->queued_ns;
    s->run_ns += job->finished_ns - job->started_ns;
    /* Only this session's thread changes its resources, so reading them here is safe. */
    s->used = s->resources.used;
    s->nallocs = s->resources.nallocs;
    if (s->used > s->peak_used) s->peak_used = s->used;
    if (s->nallocs > s->peak_allocs) s->peak_allocs = s->nallocs;
    pthread_mutex_unlock(&list_mutex);
    rc_local_monitor_update(s->id, &s->resources, s->jobs, s->wait_ns, s->run_ns);
}

void rc_session_set_pid(rc_session *s, uint32_t pid)
{
    pthread_mutex_lock(&list_mutex);
    s->pid = pid;
    if (s->listed) push_event(s, RC_EVENT_CONNECT);
    pthread_mutex_unlock(&list_mutex);
}

uint32_t rc_session_sample(rc_session_stat *out, uint64_t *busy_ns, uint32_t max,
                           uint32_t *queue_len, uint64_t *sample_ns)
{
    uint32_t n = 0, queued = 0;
    pthread_mutex_lock(&list_mutex);
    uint64_t now = now_ns();
    for (rc_session *s = list_head; s; s = s->next) {
        if (s->state == RC_STATE_WAIT) ++queued;
        if (n >= max) continue;
        fill_stat(&out[n], s, s->state);
        if (busy_ns) {
            busy_ns[n] = s->run_ns;
            if (s->active_since_ns) busy_ns[n] += now - s->active_since_ns;
        }
        ++n;
    }
    for (unsigned k = 1; k <= RC_CLOSED_KEEP && n < max; ++k) {   /* newest first */
        unsigned i = (closed_next + RC_CLOSED_KEEP - k) % RC_CLOSED_KEEP;
        if (closed[i].closed_ns && now - closed[i].closed_ns < RC_CLOSED_KEEP_NS) {
            out[n] = closed[i].stat;
            if (busy_ns) busy_ns[n] = out[n].run_ns;
            ++n;
        }
    }
    pthread_mutex_unlock(&list_mutex);
    if (queue_len) *queue_len = queued;
    if (sample_ns) *sample_ns = now;
    return n;
}

uint32_t rc_session_snapshot(rc_session_stat *out, uint32_t max, uint32_t *queue_len)
{
    return rc_session_sample(out, NULL, max, queue_len, NULL);
}

void rc_session_error(rc_session *s, uint32_t op, int status, uint64_t size)
{
    pthread_mutex_lock(&list_mutex);
    if (s->listed) {
        rc_event *e = push_event(s, RC_EVENT_ERROR);
        e->op = op;
        e->status = status;
        e->a = size;
    }
    pthread_mutex_unlock(&list_mutex);
}

uint32_t rc_session_events(uint64_t since, rc_event *out, uint32_t max, rc_events_hdr *hdr)
{
    uint32_t n = 0;
    pthread_mutex_lock(&list_mutex);
    uint64_t oldest = last_seq > RC_EVENT_KEEP ? last_seq - RC_EVENT_KEEP + 1 : 1;
    uint64_t from = since + 1;
    hdr->lost = 0;
    if (since > last_seq) from = last_seq + 1;   /* server restarted: monitor asks beyond the end */
    if (from < oldest) {
        hdr->lost = (uint32_t)(oldest - from);
        from = oldest;
    }
    for (uint64_t q = from; q <= last_seq && n < max; ++q) out[n++] = events[q % RC_EVENT_KEEP];
    hdr->nevents = n;
    hdr->last_seq = last_seq;
    pthread_mutex_unlock(&list_mutex);
    return n;
}

void rc_session_cleanup(rc_session *s)
{
    rc_job job;
    /* One worker owns the session. No concurrent dispatch can touch its resources. */
    if (rc_session_job_begin(s, &job, 1) == 0) {
        rc_gpu_close(&s->gpu, &s->resources);
        rc_session_job_done(s, &job);
    }
    if (s->listed) {
        pthread_mutex_lock(&list_mutex);
        rc_session **p = &list_head;
        while (*p && *p != s) p = &(*p)->next;
        if (*p) *p = s->next;
        s->listed = 0;
        fill_stat(&closed[closed_next].stat, s, RC_STATE_CLOSED);
        closed[closed_next].closed_ns = now_ns();
        closed_next = (closed_next + 1) % RC_CLOSED_KEEP;
        rc_event *e = push_event(s, RC_EVENT_CLOSE);
        e->a = s->jobs;
        e->b = s->wait_ns;
        e->c = s->run_ns;
        e->d = s->peak_used;
        pthread_mutex_unlock(&list_mutex);
    }
    fprintf(stderr, "[session %" PRIu64 "] closed jobs=%" PRIu64
            " wait_ns=%" PRIu64 " run_ns=%" PRIu64 "\n",
            s->id, s->jobs, s->wait_ns, s->run_ns);
}
