#include <assert.h>
#include <stdio.h>
#include <time.h>
#include "../../server/scheduler.h"

typedef struct {
    rc_scheduler *scheduler;
    int id, result, *order, *count;
    rc_job job;
} waiter;

static void pause_ms(void)
{
    struct timespec t = {0, 1000000};
    nanosleep(&t, NULL);
}

static void wait_for_queue(rc_scheduler *s, int expected)
{
    for (int attempt = 0; attempt < 5000; ++attempt) {
        int n = 0;
        pthread_mutex_lock(&s->mutex);
        for (rc_job *it = s->head; it; it = it->next) ++n;
        pthread_mutex_unlock(&s->mutex);
        if (n == expected) return;
        pause_ms();
    }
    assert(!"scheduler queue timed out");
}

static void *run_waiter(void *arg)
{
    waiter *w = arg;
    w->result = rc_scheduler_enter(w->scheduler, &w->job, 0);
    if (!w->result) {
        /* Token ownership serializes these accesses, without relying on mutex wake order. */
        w->order[(*w->count)++] = w->id;
        rc_scheduler_leave(w->scheduler, &w->job);
    }
    return NULL;
}

int main(void)
{
    rc_scheduler s;
    assert(rc_scheduler_init(&s) == 0);
    rc_job running;
    assert(rc_scheduler_enter(&s, &running, 0) == 0);
    int order[4] = {0}, count = 0;
    waiter w[4]; pthread_t threads[4];
    for (int i = 0; i < 4; ++i) {
        w[i] = (waiter){.scheduler=&s, .id=i, .order=order, .count=&count};
        assert(pthread_create(&threads[i], NULL, run_waiter, &w[i]) == 0);
        wait_for_queue(&s, i + 1);
    }
    pthread_mutex_lock(&s.mutex);
    assert(s.active == &running && running.state == RC_JOB_RUNNING);
    assert(count == 0); /* A launch return must not relinquish a still-running job. */
    pthread_mutex_unlock(&s.mutex);
    rc_scheduler_leave(&s, &running);
    for (int i = 0; i < 4; ++i) {
        assert(pthread_join(threads[i], NULL) == 0);
        assert(!w[i].result && order[i] == i && w[i].job.state == RC_JOB_DONE);
        assert(w[i].job.started_ns >= w[i].job.queued_ns);
        assert(w[i].job.finished_ns >= w[i].job.started_ns);
    }

    assert(rc_scheduler_enter(&s, &running, 0) == 0);
    for (int i = 0; i < 4; ++i) {
        assert(pthread_create(&threads[i], NULL, run_waiter, &w[i]) == 0);
        wait_for_queue(&s, i + 1);
    }
    rc_scheduler_stop(&s);
    for (int i = 0; i < 4; ++i) {
        assert(pthread_join(threads[i], NULL) == 0);
        assert(w[i].result == -1 && w[i].job.state == RC_JOB_CANCELLED);
    }
    assert(running.state == RC_JOB_RUNNING);
    rc_scheduler_leave(&s, &running);
    rc_job cleanup;
    assert(rc_scheduler_enter(&s, &cleanup, 1) == 0);
    rc_scheduler_leave(&s, &cleanup);
    rc_scheduler_destroy(&s);
    puts("test_scheduler: PASS");
    return 0;
}
