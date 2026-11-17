#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "connection.h"
#include "gpu.h"

static volatile sig_atomic_t stopping;
static void stop_server(int signal_number) { (void)signal_number; stopping = 1; }

int main(int argc, char **argv)
{
    unsigned long port = RC_DEFAULT_PORT;
    if (argc > 2) { fprintf(stderr, "usage: %s [port]\n", argv[0]); return 1; }
    if (argc == 2) {
        char *end;
        errno = 0;
        port = strtoul(argv[1], &end, 10);
        if (errno || !argv[1][0] || *end || !port || port > 65535) {
            fprintf(stderr, "invalid port\n"); return 1;
        }
    }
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
    int result = rc_connection_run((unsigned short)port, &scheduler, &stopping);
    rc_scheduler_destroy(&scheduler);
    return result ? 1 : 0;
}
