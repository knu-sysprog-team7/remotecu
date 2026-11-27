#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "connection.h"
#include "gpu.h"
#include "monitor.h"
#include "local_monitor.h"

static volatile sig_atomic_t stopping;
static void stop_server(int signal_number) { (void)signal_number; stopping = 1; }

static int parse_port(const char *text, unsigned long *port)
{
    char *end;
    errno = 0;
    *port = strtoul(text, &end, 10);
    return errno || !text[0] || *end || !*port || *port > 65535 ? -1 : 0;
}

int main(int argc, char **argv)
{
    unsigned long port = RC_DEFAULT_PORT, monitor_port = 0;
    int have_port = 0;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--monitor") == 0 && i + 1 < argc) {
            if (parse_port(argv[++i], &monitor_port)) { fprintf(stderr, "invalid monitor port\n"); return 1; }
        } else if (!have_port && argv[i][0] != '-') {
            if (parse_port(argv[i], &port)) { fprintf(stderr, "invalid port\n"); return 1; }
            have_port = 1;
        } else {
            fprintf(stderr, "usage: %s [port] [--monitor port]\n", argv[0]);
            return 1;
        }
    }
    if (monitor_port && monitor_port == port) { fprintf(stderr, "monitor port must differ\n"); return 1; }
    struct sigaction action;
    memset(&action, 0, sizeof action);
    action.sa_handler = stop_server;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) || sigaction(SIGTERM, &action, NULL)) {
        perror("sigaction"); return 1;
    }
    if (rc_gpu_init()) return 1;
    rc_scheduler scheduler;
    int error = rc_scheduler_init(&scheduler);
    if (error) { fprintf(stderr, "scheduler init: %s\n", strerror(error)); return 1; }
    if (monitor_port && rc_monitor_start((unsigned short)monitor_port, &scheduler, &stopping)) {
        rc_scheduler_destroy(&scheduler);
        return 1;
    }
    rc_local_monitor_log_open();
    const char *local_socket = getenv("RCUDA_MONITOR_SOCK");
    if (local_socket && *local_socket && rc_local_monitor_start(&scheduler, &stopping, (unsigned)port, (unsigned)monitor_port))
        fprintf(stderr, "local TUI socket unavailable: %s\n", strerror(errno));
    int result = rc_connection_run((unsigned short)port, &scheduler, &stopping);
    rc_local_monitor_stop();
    rc_local_monitor_log_close();
    rc_monitor_stop();
    rc_scheduler_destroy(&scheduler);
    return result ? 1 : 0;
}
