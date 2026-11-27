#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/time.h>
#include "../common/io.h"
#include "local_monitor.h"
#include "connection.h"
#include "dispatch.h"

typedef struct rc_connections rc_connections;
typedef struct {
    rc_connections *owner;
    pthread_t thread;
    int fd, active, done;
    uint64_t id;
} rc_worker;

struct rc_connections {
    pthread_mutex_t mutex;
    rc_worker workers[RC_MAX_CLIENTS];
    rc_scheduler *scheduler;
};

void rc_connection_serve(int fd, uint64_t id, rc_scheduler *scheduler)
{
    rc_session *s = calloc(1, sizeof *s);
    if (!s) { rc_reply(fd, RC_OUT_OF_MEMORY, NULL, 0); return; }
    rc_session_init(s, fd, id, scheduler);
    rc_local_monitor_register(id, fd);
    int status = rc_session_open(s);
    if (status) {
        rc_reply(fd, status, NULL, 0);
    } else {
        for (;;) {
            rc_req_hdr h;
            if (rc_recv_all(fd, &h, sizeof h)) break;
            rc_local_monitor_request(id, h.op);
            if (rc_validate_header(&h)) {
                /* Reject before allocation. Close: the invalid frame is not drained. */
                rc_reply(fd, RC_INVALID_VALUE, NULL, 0);
                break;
            }
            void *payload = h.len ? malloc((size_t)h.len) : NULL;
            if (h.len && !payload) { rc_reply(fd, RC_OUT_OF_MEMORY, NULL, 0); break; }
            if (h.len && rc_recv_all(fd, payload, (size_t)h.len)) { free(payload); break; }
            int keep = rc_dispatch(s, &h, payload);
            free(payload);
            if (!keep) break;
        }
    }
    rc_session_cleanup(s);
    rc_local_monitor_unregister(id);
    free(s);
}

static void *worker_main(void *arg)
{
    rc_worker *worker = arg;
    rc_connection_serve(worker->fd, worker->id, worker->owner->scheduler);
    pthread_mutex_lock(&worker->owner->mutex);
    close(worker->fd);
    worker->fd = -1;
    worker->done = 1;
    pthread_mutex_unlock(&worker->owner->mutex);
    return NULL;
}

static int configure_socket(int fd)
{
    int one = 1;
    struct timeval timeout = {RC_IO_TIMEOUT_SEC, 0};
    return setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one) ||
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout) ||
        fcntl(fd, F_SETFD, FD_CLOEXEC) == -1 ? -1 : 0;
}

static void reap_workers(rc_connections *connections)
{
    for (int i = 0; i < RC_MAX_CLIENTS; ++i) {
        rc_worker *w = &connections->workers[i];
        pthread_mutex_lock(&connections->mutex);
        int done = w->active && w->done;
        pthread_mutex_unlock(&connections->mutex);
        if (done) {
            pthread_join(w->thread, NULL);
            /* Only this accept thread allocates slots. The worker has exited. */
            w->active = 0;
        }
    }
}

int rc_connection_run(unsigned short port, rc_scheduler *scheduler,
                      const volatile sig_atomic_t *stopping)
{
    rc_connections connections;
    memset(&connections, 0, sizeof connections);
    connections.scheduler = scheduler;
    int error = pthread_mutex_init(&connections.mutex, NULL);
    if (error) { fprintf(stderr, "pthread_mutex_init: %s\n", strerror(error)); return -1; }
    int listener = socket(AF_INET, SOCK_STREAM, 0), result = -1;
    if (listener < 0) { perror("socket"); goto done; }
    int one = 1;
    if (setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) ||
        fcntl(listener, F_SETFD, FD_CLOEXEC) == -1 ||
        fcntl(listener, F_SETFL, O_NONBLOCK) == -1) { perror("listener setup"); goto close_listener; }
    struct sockaddr_in address;
    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(port);
    if (bind(listener, (struct sockaddr *)&address, sizeof address) ||
        listen(listener, RC_LISTEN_BACKLOG)) { perror("listen/bind"); goto close_listener; }
    fprintf(stderr, "rcuda-server: listening on port %u, max sessions %d\n", port, RC_MAX_CLIENTS);
    result = 0;
    uint64_t next_id = 1;
    while (!*stopping) {
        reap_workers(&connections);
        struct pollfd descriptor = {listener, POLLIN, 0};
        int ready = poll(&descriptor, 1, 100);
        if (ready < 0) {
            if (errno == EINTR) continue;
            perror("poll"); result = -1; break;
        }
        if (!ready) continue;
        if (!(descriptor.revents & POLLIN)) { result = -1; break; }
        int fd = accept(listener, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            perror("accept"); result = -1; break;
        }
        if (configure_socket(fd)) { perror("client socket setup"); close(fd); continue; }
        pthread_mutex_lock(&connections.mutex);
        rc_worker *w = NULL;
        for (int i = 0; i < RC_MAX_CLIENTS; ++i)
            if (!connections.workers[i].active) { w = &connections.workers[i]; break; }
        if (!w) {
            pthread_mutex_unlock(&connections.mutex);
            close(fd);
            continue;
        }
        w->owner = &connections;
        w->fd = fd; w->id = next_id++; w->active = 1; w->done = 0;
        error = pthread_create(&w->thread, NULL, worker_main, w);
        if (error) {
            fprintf(stderr, "pthread_create: %s\n", strerror(error));
            close(fd); w->fd = -1; w->active = 0;
        }
        pthread_mutex_unlock(&connections.mutex);
    }
close_listener:
    close(listener);
    rc_scheduler_stop(scheduler);
    pthread_mutex_lock(&connections.mutex);
    for (int i = 0; i < RC_MAX_CLIENTS; ++i) {
        rc_worker *w = &connections.workers[i];
        if (w->active && w->fd >= 0) shutdown(w->fd, SHUT_RDWR);
    }
    pthread_mutex_unlock(&connections.mutex);
    /* No registry or scheduler mutex is held while waiting for cleanup. */
    for (int i = 0; i < RC_MAX_CLIENTS; ++i)
        if (connections.workers[i].active) pthread_join(connections.workers[i].thread, NULL);
done:
    pthread_mutex_destroy(&connections.mutex);
    return result;
}
