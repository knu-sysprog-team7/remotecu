#include <assert.h>
#include <string.h>
#include <time.h>
#include "scheduler.h"

static uint64_t now_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

int rc_scheduler_init(rc_scheduler *s)
{
    memset(s, 0, sizeof *s);
    int e = pthread_mutex_init(&s->mutex, NULL);
    if (e) return e;
    e = pthread_cond_init(&s->changed, NULL);
    if (e) pthread_mutex_destroy(&s->mutex);
    return e;
}

static void unlink_job(rc_scheduler *s, rc_job *j)
{
    rc_job *previous = NULL, *it = s->head;
    while (it && it != j) { previous = it; it = it->next; }
    assert(it == j);
    if (previous) previous->next = j->next;
    else s->head = j->next;
    if (s->tail == j) s->tail = previous;
    j->next = NULL;
}

int rc_scheduler_enter_for(rc_scheduler *s, rc_job *j, int cleanup, uint64_t owner_id)
{
    memset(j, 0, sizeof *j);
    j->state = RC_JOB_WAITING;
    j->owner_id = owner_id;
    j->queued_ns = now_ns();
    pthread_mutex_lock(&s->mutex);
    if (s->tail) s->tail->next = j;
    else s->head = j;
    s->tail = j;
    for (;;) {
        if (s->stopping && !cleanup) {
            unlink_job(s, j);
            j->state = RC_JOB_CANCELLED;
            j->finished_ns = now_ns();
            pthread_cond_broadcast(&s->changed);
            pthread_mutex_unlock(&s->mutex);
            return -1;
        }
        if (!s->active && s->head == j) break;
        pthread_cond_wait(&s->changed, &s->mutex);
    }
    unlink_job(s, j);
    s->active = j;
    j->state = RC_JOB_RUNNING;
    j->started_ns = now_ns();
    pthread_mutex_unlock(&s->mutex);
    return 0;
}

int rc_scheduler_enter(rc_scheduler *s, rc_job *j, int cleanup)
{
    return rc_scheduler_enter_for(s, j, cleanup, 0);
}

void rc_scheduler_leave(rc_scheduler *s, rc_job *j)
{
    pthread_mutex_lock(&s->mutex);
    assert(s->active == j && j->state == RC_JOB_RUNNING);
    j->finished_ns = now_ns();
    j->state = RC_JOB_DONE;
    s->active = NULL;
    pthread_cond_broadcast(&s->changed);
    pthread_mutex_unlock(&s->mutex);
}

void rc_scheduler_stop(rc_scheduler *s)
{
    pthread_mutex_lock(&s->mutex);
    s->stopping = 1;
    pthread_cond_broadcast(&s->changed);
    pthread_mutex_unlock(&s->mutex);
}

void rc_scheduler_destroy(rc_scheduler *s)
{
    assert(!s->head && !s->active);
    pthread_cond_destroy(&s->changed);
    pthread_mutex_destroy(&s->mutex);
}
