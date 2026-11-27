#define _POSIX_C_SOURCE 200809L
#include "metrics.h"
#include "../common/process_identity.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* rc_call_locked serializes calls under g_lock. No second metrics mutex needed. */
static int enabled=-1;
static char path[512], server[300]="not connected";
static const char *connection_state = "CONNECTING";
static unsigned long long pid_start;
static unsigned long long sent_total, received_total, requests;
static unsigned op_current;
static struct { uint64_t count, elapsed, bytes; } calls[RC_CALL_TYPES];
static struct {
    rc_monitor_rec record;
    unsigned long long seq;
    size_t bytes;
    char kernel[88];
} recent[RC_RECENT_CALLS];
static char kernels[RC_MAX_FUNCS][88];
static double last_ms;
static int last_status, in_flight;
static void initialize(void) {
    if(enabled!=-1) return;
    const char *flag=getenv("RCUDA_METRICS");
    enabled=flag && strcmp(flag,"1")==0;
    if(!enabled) return;
    rc_process_identity((long)getpid(), &pid_start);
    const char *custom=getenv("RCUDA_CLIENT_STATUS");
    if(custom && *custom) snprintf(path,sizeof(path),"%s",custom);
    else snprintf(path,sizeof(path),"/tmp/rcuda-client-%lu-%ld.status",
                   (unsigned long)getuid(),(long)getpid());
}
int rc_metric_enabled(void)
{
    initialize();
    return enabled;
}

static void publish(void) {
    initialize(); if(!enabled) return;
    char temp[sizeof(path)+16];
    if(snprintf(temp,sizeof(temp),"%s.tmpXXXXXX",path)>=(int)sizeof(temp)) return;
    int fd=mkstemp(temp);
    if(fd<0) return;
    (void)fchmod(fd,0600);
    FILE *file = fdopen(fd, "w");
    if (!file) {
        close(fd);
        unlink(temp);
        return;
    }
    fprintf(file,
       "RCMCLIENT1\nPID %ld\nPID_START %llu\nSERVER %s\nCONNECTION %s\nOP %u\n"
       "INFLIGHT %d\nREQUESTS %llu\nSENT %llu\nRECEIVED %llu\nSTATUS %d\nELAPSED_MS %.6f\n",
       (long)getpid(), pid_start, server, connection_state, op_current, in_flight,
       requests, sent_total, received_total, last_status, last_ms);
    for (unsigned op = 1; op < RC_CALL_TYPES; ++op) {
        if (!calls[op].count) continue;
        fprintf(file, "CALL %u %llu %llu %llu\n", op, (unsigned long long)calls[op].count,
                (unsigned long long)calls[op].elapsed, (unsigned long long)calls[op].bytes);
    }
    for (unsigned i = 0; i < RC_RECENT_CALLS && i < requests; ++i) {
        unsigned index = (requests - 1 - i) % RC_RECENT_CALLS;
        const rc_monitor_rec *r = &recent[index].record;
        fprintf(file, "RECENT %llu %u %d %llu %llu %zu\t%s\t%s\n",
                recent[index].seq, r->op, r->status, (unsigned long long)r->start_ns,
                (unsigned long long)r->dur_ns, recent[index].bytes,
                *recent[index].kernel ? recent[index].kernel : "-",
                r->op == OP_LAUNCH && *r->name ? r->name : "-");
    }
    fputs("END\n", file);
    int ok = !ferror(file);
    if (fclose(file) != 0) ok = 0;
    if (ok && rename(temp, path) == 0) return;
    unlink(temp);
}
void rc_metric_server(const char *host,const char *port) {
    initialize();if(!enabled) return;
    snprintf(server,sizeof(server),"%s:%s",host,port);
    publish();
}
void rc_metric_connection(const char *state)
{
    initialize();
    if (!enabled) return;
    connection_state = state;
    publish();
}
void rc_metric_start(uint32_t op)
{
    op_current = op;
    in_flight = 1;
    publish();
}

void rc_metric_end(const rc_monitor_rec *r, size_t sent, size_t received, size_t copy_bytes)
{
    op_current = r->op;
    in_flight = 0;
    unsigned index = requests++ % RC_RECENT_CALLS;
    sent_total += sent;
    received_total += received;
    last_status = r->status;
    last_ms = r->dur_ns / 1e6;
    if (r->op < RC_CALL_TYPES) {
        ++calls[r->op].count;
        calls[r->op].elapsed += r->dur_ns;
        calls[r->op].bytes += copy_bytes;
    }
    if (r->op == OP_REGISTER_FUNC && !r->status && r->func_id < RC_MAX_FUNCS) {
        char *name = kernels[r->func_id];
        snprintf(name, sizeof kernels[0], "%s", r->name);
        for (size_t i = 0; name[i]; ++i)
            if ((unsigned char)name[i] < 32 || name[i] == 127) name[i] = '?';
    }
    recent[index].record = *r;
    recent[index].seq = requests;
    recent[index].bytes = copy_bytes;
    recent[index].kernel[0] = '\0';
    if (r->op == OP_LAUNCH) {
        const char *name = r->func_id < RC_MAX_FUNCS ? kernels[r->func_id] : "";
        if (*name)
            snprintf(recent[index].kernel, sizeof recent[index].kernel, "%s", name);
        else
            snprintf(recent[index].kernel, sizeof recent[index].kernel, "kernel #%u", r->func_id);
    }
    publish();
}
