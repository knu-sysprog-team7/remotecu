#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "../common/io.h"
#include "../protocol.h"

/* Loopback test proxy. One client at a time is enough for bench/compare. */
static int set_low_latency(int fd)
{
    int enable = 1;
    return setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enable, sizeof enable);
}

static int wait_before_forwarding(long delay_us)
{
    if (delay_us == 0) return 0;
    struct timespec duration = {
        .tv_sec = delay_us / 1000000L,
        .tv_nsec = (delay_us % 1000000L) * 1000L
    };
    while (nanosleep(&duration, &duration) != 0) {
        if (errno != EINTR) return -1;
    }
    return 0;
}

static int forward_payload(int from, int to, uint64_t remaining)
{
    char data[16384];
    while (remaining > 0) {
        size_t size = remaining > sizeof data ? sizeof data : (size_t)remaining;
        if (rc_recv_all(from, data, size) != 0 || rc_send_all(to, data, size) != 0)
            return -1;
        remaining -= size;
    }
    return 0;
}

static void forward_session(int client, int upstream, long delay_us)
{
    rc_req_hdr request;
    while (rc_recv_all(client, &request, sizeof request) == 0) {
        /* Delay once per request, before forwarding its header and payload.
         * HELLO and BYE manage the connection and are outside this delay. */
        if (request.op != OP_HELLO && request.op != OP_BYE &&
            wait_before_forwarding(delay_us) != 0) {
            perror("request delay");
            return;
        }
        if (rc_send_all(upstream, &request, sizeof request) != 0 ||
            forward_payload(client, upstream, request.len) != 0) return;
        if (request.op == OP_BYE) return; /* BYE has no response. */

        rc_resp_hdr response;
        if (rc_recv_all(upstream, &response, sizeof response) != 0 ||
            rc_send_all(client, &response, sizeof response) != 0 ||
            forward_payload(upstream, client, response.len) != 0) return;
    }
}

static long parse_number(const char *text, long minimum, long maximum)
{
    char *end;
    errno = 0;
    long value = strtol(text, &end, 10);
    if (errno || end == text || *end || value < minimum || value > maximum) return -1;
    return value;
}

static struct sockaddr_in loopback(long port)
{
    return (struct sockaddr_in){
        .sin_family = AF_INET,
        .sin_port = htons((unsigned short)port),
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
}

int main(int argc, char **argv)
{
    long listen_port = argc == 4 ? parse_number(argv[1], 1024, 65535) : -1;
    long upstream_port = argc == 4 ? parse_number(argv[2], 1, 65535) : -1;
    long delay_us = argc == 4 ? parse_number(argv[3], 0, LONG_MAX) : -1;
    if (listen_port < 0 || upstream_port < 0 || delay_us < 0 || listen_port == upstream_port) {
        fprintf(stderr, "Usage: %s <listen-port> <server-port> <request-delay-us>\n", argv[0]);
        return 2;
    }

    struct sockaddr_in local = loopback(listen_port);
    struct sockaddr_in server = loopback(upstream_port);
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0) {
        perror("proxy socket");
        return 1;
    }
    int enable = 1;
    if (setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof enable) != 0 ||
        bind(listener, (const struct sockaddr *)&local, sizeof local) != 0 ||
        listen(listener, 8) != 0) {
        perror("proxy listen");
        close(listener);
        return 1;
    }
    printf("Listening on 127.0.0.1:%ld -> 127.0.0.1:%ld | request delay = %ld us\n",
           listen_port, upstream_port, delay_us);
    fflush(stdout);

    for (;;) {
        int client = accept(listener, NULL, NULL);
        if (client < 0) {
            if (errno == EINTR) continue;
            perror("proxy accept");
            break;
        }
        int upstream = socket(AF_INET, SOCK_STREAM, 0);
        if (upstream < 0) {
            perror("upstream socket");
        } else {
            if (set_low_latency(client) != 0 || set_low_latency(upstream) != 0 ||
                connect(upstream, (const struct sockaddr *)&server, sizeof server) != 0) {
                perror("upstream connection");
            } else {
                forward_session(client, upstream, delay_us);
            }
            close(upstream);
        }
        close(client);
    }
    close(listener);
    return 1;
}
