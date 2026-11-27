#define _POSIX_C_SOURCE 200809L
#include "local_monitor.h"
#include "session.h"
#include "../common/monitor_format.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* The monitor owns copies, never reads rc_session owned by a worker. */
typedef struct {
    uint64_t id, memory, requests, jobs, wait_ns, run_ns;
    uint32_t last_op;
    int present;
} entry;
static entry entries[RC_MAX_CLIENTS], recent_entries[RC_CLOSED_KEEP];
static unsigned recent_next;
static pthread_mutex_t guard = PTHREAD_MUTEX_INITIALIZER;
static pthread_t thread;
static rc_scheduler *sched;
static const volatile sig_atomic_t *stop_requested;
static int started, listener = -1;
static unsigned work_port, status_port;
static volatile sig_atomic_t closing;
static char socket_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
static int log_fd = -1;
static int log_error_reported;
static pthread_mutex_t log_guard = PTHREAD_MUTEX_INITIALIZER;

void rc_local_monitor_log_open(void)
{
    const char *path = getenv("RCUDA_SERVER_LOG");
    if (!path || !*path) path = RC_DEFAULT_SERVER_LOG;
    log_fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (log_fd < 0) fprintf(stderr, "server log %s: %s\n", path, strerror(errno));
    log_error_reported = 0;
}

void rc_local_monitor_log_close(void)
{
    /* The main thread closes the log after joining all client workers. */
    if (log_fd >= 0) close(log_fd);
    log_fd = -1;
}

static void log_event(uint64_t id, const char *event, const char *format, ...)
{
    if (log_fd < 0) return;
    char detail[256];
    va_list args;
    va_start(args, format);
    int length = vsnprintf(detail, sizeof detail, format, args);
    va_end(args);
    if (length < 0 || (size_t)length >= sizeof detail) return;

    pthread_mutex_lock(&log_guard);
    struct timespec now = {0};
    struct tm utc;
    char timestamp[24] = "unknown-time";
    if (clock_gettime(CLOCK_REALTIME, &now) == 0 && gmtime_r(&now.tv_sec, &utc))
        strftime(timestamp, sizeof timestamp, "%Y-%m-%dT%H:%M:%S", &utc);

    char line[384];
    length = snprintf(line, sizeof line, "%s.%03ldZ %s sid=%" PRIu64
                      " server_pid=%ld %s\n", timestamp, now.tv_nsec / 1000000L,
                      event, id, (long)getpid(), detail);
    if (length > 0 && (size_t)length < sizeof line) {
        ssize_t written;
        do {
            written = write(log_fd, line, (size_t)length);
        } while (written < 0 && errno == EINTR);
        if (written != length && !log_error_reported) {
            fprintf(stderr, "server log write: %s\n",
                    strerror(written < 0 ? errno : EIO));
            log_error_reported = 1;
        }
    }
    pthread_mutex_unlock(&log_guard);
}

void rc_local_monitor_job(uint64_t id, const char *operation, int status,
                    uint64_t wait_ns, uint64_t run_ns)
{
    log_event(id, "JOB", "op=%s status=%d wait_ns=%" PRIu64 " run_ns=%" PRIu64,
              operation, status, wait_ns, run_ns);
}

static entry *find(uint64_t id) {
    for (int i=0;i<RC_MAX_CLIENTS;i++)
        if (entries[i].present && entries[i].id==id) return &entries[i];
    return NULL;
}
void rc_local_monitor_register(uint64_t id, int fd) {
    if (log_fd >= 0) {
        struct sockaddr_in peer;
        socklen_t size = sizeof peer;
        char ip[INET_ADDRSTRLEN];
        if (getpeername(fd, (struct sockaddr *)&peer, &size) == 0 &&
            size >= sizeof peer && peer.sin_family == AF_INET &&
            inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof ip)) {
            log_event(id, "CONNECT", "peer=%s:%u", ip, (unsigned)ntohs(peer.sin_port));
        } else {
            log_event(id, "CONNECT", "peer=unknown");
        }
    }
    pthread_mutex_lock(&guard);
    for (int i=0;i<RC_MAX_CLIENTS;i++) if (!entries[i].present) {
        entries[i]=(entry){.id=id,.present=1}; break;
    }
    pthread_mutex_unlock(&guard);
}
void rc_local_monitor_unregister(uint64_t id) {
    entry closed = {0};
    pthread_mutex_lock(&guard);
    entry *e=find(id);
    if(e) {
        closed = *e;
        recent_entries[recent_next++ % RC_CLOSED_KEEP] = closed;
        memset(e,0,sizeof(*e));
    }
    pthread_mutex_unlock(&guard);
    log_event(id, "DISCONNECT", "requests=%" PRIu64 " jobs=%" PRIu64
              " wait_ns=%" PRIu64 " run_ns=%" PRIu64, closed.requests,
              closed.jobs, closed.wait_ns, closed.run_ns);
}
void rc_local_monitor_request(uint64_t id,uint32_t opcode) {
    pthread_mutex_lock(&guard);
    entry *e=find(id);
    if(e){e->requests++;e->last_op=opcode;}
    pthread_mutex_unlock(&guard);
}
void rc_local_monitor_update(uint64_t id,const rc_resources *r,uint64_t jobs,uint64_t wait_ns,uint64_t run_ns) {
    pthread_mutex_lock(&guard);
    entry *e=find(id);
    if(e){e->memory=r->used;e->jobs=jobs;e->wait_ns=wait_ns;e->run_ns=run_ns;}
    pthread_mutex_unlock(&guard);
}

void rc_local_monitor_detail(rc_scheduler *scheduler, rc_monitor_detail *detail)
{
    memset(detail, 0, sizeof *detail);
    pthread_mutex_lock(&guard);
    for (int i = 0; i < RC_MAX_CLIENTS && detail->nsessions < RC_MONITOR_DETAIL_MAX; ++i)
        if (entries[i].present)
            detail->sessions[detail->nsessions++] =
                (rc_session_requests){entries[i].id, entries[i].requests};
    pthread_mutex_unlock(&guard);

    pthread_mutex_lock(&scheduler->mutex);
    for (rc_job *job = scheduler->head; job && detail->nqueued < RC_MONITOR_DETAIL_MAX;
         job = job->next)
        detail->queue[detail->nqueued++] = job->owner_id;
    pthread_mutex_unlock(&scheduler->mutex);
}

static void write_snapshot(int fd) {
    char buffer[16384]; size_t used=0;
    rc_session_stat sessions[RC_STATS_MAX];
    uint64_t busy_ns[RC_STATS_MAX], sample_ns;
    uint32_t nsessions = rc_session_sample(sessions, busy_ns, RC_STATS_MAX, NULL, &sample_ns);
    entry copy[RC_STATS_MAX];
    pthread_mutex_lock(&guard);
    memcpy(copy, entries, sizeof entries);
    memcpy(copy + RC_MAX_CLIENTS, recent_entries, sizeof recent_entries);
    pthread_mutex_unlock(&guard);
    int count=0;
    for(int i=0;i<RC_MAX_CLIENTS;i++) if(copy[i].present) count++;
    used+=(size_t)snprintf(buffer+used,sizeof(buffer)-used,"RCMON1\nCLIENTS %d\n",count);
    for(int i=0;i<RC_MAX_CLIENTS;i++) if(copy[i].present) {
        entry *e=&copy[i];
        used+=(size_t)snprintf(buffer+used,sizeof(buffer)-used,
          "C %llu %llu %llu %llu %llu %llu %u\n",
          (unsigned long long)e->id,(unsigned long long)e->memory,
          (unsigned long long)e->requests,(unsigned long long)e->jobs,
          (unsigned long long)e->wait_ns,(unsigned long long)e->run_ns,e->last_op);
    }
    /* The scheduler mutex is NEVER held while sending or holding the monitor lock. */
    pthread_mutex_lock(&sched->mutex);
    used+=(size_t)snprintf(buffer+used,sizeof(buffer)-used,"ACTIVE %llu\n",
        (unsigned long long)(sched->active?sched->active->owner_id:0));
    int n=0;
    for(rc_job *j=sched->head;j && n<RC_MAX_CLIENTS;j=j->next) n++;
    used+=(size_t)snprintf(buffer+used,sizeof(buffer)-used,"QUEUE %d",n);
    int k=0;
    for(rc_job *j=sched->head;j && k<n;j=j->next,k++)
        used+=(size_t)snprintf(buffer+used,sizeof(buffer)-used," %llu",(unsigned long long)j->owner_id);
    pthread_mutex_unlock(&sched->mutex);
    used+=(size_t)snprintf(buffer+used,sizeof(buffer)-used,
                         "\nSAMPLE %" PRIu64 " %ld %d\n",
                         sample_ns, (long)getpid(), RC_MAX_CLIENTS);
    used += (size_t)snprintf(buffer + used, sizeof(buffer) - used,
                            "PORTS %u %u\n", work_port, status_port);
    for (uint32_t i = 0; i < nsessions; ++i) {
        const rc_session_stat *s = &sessions[i];
        uint64_t requests = 0;
        uint32_t op = 0;
        for (int j = 0; j < RC_STATS_MAX; ++j) {
            if (copy[j].present && copy[j].id == s->id) {
                requests = copy[j].requests;
                op = copy[j].last_op;
                break;
            }
        }
        used += (size_t)snprintf(buffer + used, sizeof(buffer) - used,
             "D %" PRIu64 " %u %u %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64
             " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %u\n",
             s->id, s->pid, s->state, s->used, s->quota, s->nallocs, s->jobs,
             s->wait_ns, s->run_ns, busy_ns[i], requests, op);
    }
    used+=(size_t)snprintf(buffer+used,sizeof(buffer)-used,"END\n");
    size_t off=0;
    while(off<used) {
        ssize_t w=send(fd,buffer+off,used-off,MSG_NOSIGNAL);
        if(w<0 && errno==EINTR) continue;
        if(w<=0) break;
        off+=(size_t)w;
    }
}
static void *run(void *unused) {
    (void)unused;
    while(!closing && !*stop_requested) {
        struct pollfd p={listener,POLLIN,0};
        int status=poll(&p,1,200);
        if(status<=0) continue;
        int fd=accept(listener,NULL,NULL);
        if(fd<0) continue;
        struct timeval timeout={1,0};
        setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));
        write_snapshot(fd);
        close(fd);
    }
    return NULL;
}
int rc_local_monitor_start(rc_scheduler *scheduler,const volatile sig_atomic_t *stopping,
                           unsigned cuda_port, unsigned monitor_port) {
    const char *path=getenv("RCUDA_MONITOR_SOCK");
    if (!path || !*path) {
        snprintf(socket_path,sizeof(socket_path),"/tmp/rcuda-monitor-%lu.sock",(unsigned long)getuid());
    } else {
        if(strlen(path)>=sizeof(socket_path)) return -1;
        snprintf(socket_path,sizeof(socket_path),"%s",path);
    }
    int fd=socket(AF_UNIX,SOCK_STREAM,0);
    if(fd<0) return -1;
    struct sockaddr_un addr={0};addr.sun_family=AF_UNIX;
    memcpy(addr.sun_path,socket_path,strlen(socket_path)+1);
    /* Do not blindly unlink an existing socket belonging to another server. */
    struct stat info;
    if(lstat(socket_path,&info)==0){close(fd);errno=EADDRINUSE;return -1;}
    mode_t old=umask(0077);
    int ok=bind(fd,(struct sockaddr*)&addr,sizeof(addr));
    umask(old);
    if(ok<0){close(fd);return -1;}
    if(listen(fd,4)<0){close(fd);unlink(socket_path);return -1;}
    work_port=cuda_port;status_port=monitor_port;
    sched=scheduler;stop_requested=stopping;closing=0;listener=fd;
    int rc=pthread_create(&thread,NULL,run,NULL);
    if(rc){close(fd);listener=-1;unlink(socket_path);return -1;}
    started=1;
    return 0;
}
void rc_local_monitor_stop(void) {
    if(!started) return;
    closing=1;
    pthread_join(thread,NULL);
    close(listener);listener=-1;
    unlink(socket_path);started=0;
}
