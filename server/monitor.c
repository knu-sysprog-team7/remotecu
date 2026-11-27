#include "monitor.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#include "../common/io.h"
#include "session.h"
#include "local_monitor.h"

#define RC_MONITOR_CLIENTS 8

static pthread_t thread;
static int listener = -1, started;
static volatile int quit;
static const volatile sig_atomic_t *stop_flag;
static rc_scheduler *monitor_scheduler;

static int reply_stats(int fd)
{
    struct {
        rc_stats_hdr hdr;
        rc_session_stat sessions[RC_STATS_MAX];
    } body;
    memset(&body, 0, sizeof body);
    body.hdr.nsessions = rc_session_snapshot(body.sessions, RC_STATS_MAX, &body.hdr.queue_len);
    body.hdr.max_clients = RC_MAX_CLIENTS;
    size_t size = sizeof body.hdr + body.hdr.nsessions * sizeof body.sessions[0];
    rc_resp_hdr response = {RC_SUCCESS, 0, size};
    return rc_send_all(fd, &response, sizeof response) || rc_send_all(fd, &body, size) ? -1 : 0;
}

static int reply_events(int fd, uint64_t since)
{
    static struct {               /* 16 KB: only the monitor thread uses it */
        rc_events_hdr hdr;
        rc_event events[RC_EVENT_KEEP];
    } body;
    rc_session_events(since, body.events, RC_EVENT_KEEP, &body.hdr);
    size_t size = sizeof body.hdr + body.hdr.nevents * sizeof body.events[0];
    rc_resp_hdr response = {RC_SUCCESS, 0, size};
    return rc_send_all(fd, &response, sizeof response) || rc_send_all(fd, &body, size) ? -1 : 0;
}

/* One request from a monitor. Returns -1 when the connection should be closed. */
static int serve_one(int fd)
{
    rc_req_hdr h;
    if (rc_recv_all(fd, &h, sizeof h)) return -1;
    if (h.op == OP_STATS && !h.len && !h.reserved) return reply_stats(fd);
    if (h.op == OP_MONITOR_DETAIL && !h.len && !h.reserved) {
        rc_monitor_detail body;
        rc_local_monitor_detail(monitor_scheduler, &body);
        rc_resp_hdr response = {RC_SUCCESS, 0, sizeof body};
        return rc_send_all(fd, &response, sizeof response) || rc_send_all(fd, &body, sizeof body) ? -1 : 0;
    }
    if (h.op == OP_EVENTS && h.len == 8 && !h.reserved) {
        uint64_t since;
        if (rc_recv_all(fd, &since, sizeof since)) return -1;
        return reply_events(fd, since);
    }
    rc_resp_hdr response = {RC_INVALID_VALUE, 0, 0};
    rc_send_all(fd, &response, sizeof response);
    return -1;   /* unknown payload is not drained */
}

static void *monitor_main(void *unused)
{
    (void)unused;
    /* SIGINT/SIGTERM go to the main thread, which sets the stopping flag. */
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &mask, NULL);

    int clients[RC_MONITOR_CLIENTS];
    for (int i = 0; i < RC_MONITOR_CLIENTS; ++i) clients[i] = -1;
    while (!quit && !*stop_flag) {
        struct pollfd fds[1 + RC_MONITOR_CLIENTS];
        fds[0] = (struct pollfd){listener, POLLIN, 0};
        for (int i = 0; i < RC_MONITOR_CLIENTS; ++i) fds[1 + i] = (struct pollfd){clients[i], POLLIN, 0};
        int ready = poll(fds, 1 + RC_MONITOR_CLIENTS, 200);   /* negative fds are ignored */
        if (ready <= 0) continue;
        for (int i = 0; i < RC_MONITOR_CLIENTS; ++i) {
            if (clients[i] < 0 || !fds[1 + i].revents) continue;
            if (serve_one(clients[i])) { close(clients[i]); clients[i] = -1; }
        }
        if (fds[0].revents & POLLIN) {
            int fd = accept(listener, NULL, NULL);
            if (fd < 0) continue;
            struct timeval timeout = {1, 0};   /* a stuck monitor must not stall the others */
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
            fcntl(fd, F_SETFD, FD_CLOEXEC);
            int slot = -1;
            for (int i = 0; i < RC_MONITOR_CLIENTS; ++i) if (clients[i] < 0) { slot = i; break; }
            if (slot < 0) close(fd);
            else clients[slot] = fd;
        }
    }
    for (int i = 0; i < RC_MONITOR_CLIENTS; ++i) if (clients[i] >= 0) close(clients[i]);
    return NULL;
}

int rc_monitor_start(unsigned short port, rc_scheduler *scheduler,
                     const volatile sig_atomic_t *stopping)
{
    listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0) { perror("monitor socket"); return -1; }
    int one = 1;
    struct sockaddr_in address;
    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);   /* never 0.0.0.0 */
    address.sin_port = htons(port);
    if (setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) ||
        fcntl(listener, F_SETFD, FD_CLOEXEC) == -1 || fcntl(listener, F_SETFL, O_NONBLOCK) == -1 ||
        bind(listener, (struct sockaddr *)&address, sizeof address) || listen(listener, 4)) {
        perror("monitor listen/bind");
        close(listener);
        listener = -1;
        return -1;
    }
    stop_flag = stopping;
    monitor_scheduler = scheduler;
    int error = pthread_create(&thread, NULL, monitor_main, NULL);
    if (error) {
        fprintf(stderr, "monitor pthread_create: %s\n", strerror(error));
        close(listener);
        listener = -1;
        return -1;
    }
    started = 1;
    fprintf(stderr, "rcuda-server: monitor on 127.0.0.1:%u\n", port);
    return 0;
}

void rc_monitor_stop(void)
{
    if (!started) return;
    quit = 1;
    pthread_join(thread, NULL);
    close(listener);
    listener = -1;
    started = 0;
}
