/* connection.c — 서버와의 연결, 요청-응답 1회, 종료 처리 (1단계, 7단계)
 *
 * 연결은 프로세스당 소켓 하나다. 처음 CUDA 호출이 들어올 때 연결한다(지연 연결).
 * nvcc가 만든 코드는 main() 전에 __cudaRegisterFatBinary를 부르므로 실제로는 그때 연결된다.
 * 접속할 서버는 환경변수 RCUDA_SERVER("host:port" 또는 "host")로 정한다.
 *
 * 환경변수 RCUDA_MONITOR(소켓 경로)가 있으면 요청마다 호출 기록을 모니터(rcuda-top client)로
 * 보낸다. 기록 형식은 common/monitor.h. 모니터가 없거나 느려도 앱은 기다리지 않는다.
 */
#define _GNU_SOURCE
#include <netdb.h> /* getaddrinfo: "host:port" 문자열 → 소켓 주소 */
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h> /* socket, connect, setsockopt */
#include <sys/un.h>     /* sockaddr_un: 모니터 소켓 주소 */
#include <errno.h>
#include <time.h>
#include <unistd.h>

#include "../common/io.h"
#include "../common/monitor.h"
#include "internal.h"
#include "metrics.h"

static int g_sock = -1;                                    /* 서버와 연결된 소켓 하나 */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER; /* 요청-응답 쌍이 섞이지 않게 */

static int g_mon = -1;                 /* 모니터로 기록을 보내는 소켓. RCUDA_MONITOR가 없으면 -1 */
static struct sockaddr_un g_mon_addr;  /* 모니터 소켓 경로 */
static char monitor_endpoint[sizeof ((rc_monitor_rec *)0)->name];

void rc_lock(void) { pthread_mutex_lock(&g_lock); }
void rc_unlock(void) { pthread_mutex_unlock(&g_lock); }

/* rc_die는 보통 g_lock을 잡은 채로 불린다. exit()는 아래 rc_fini(destructor)를 실행하는데,
 * rc_fini가 g_lock을 기다리면 자기 자신을 기다리는 데드락이 된다.
 * 그래서 rc_fini는 trylock으로 잠금을 시도하고, 실패하면 BYE 없이 끝낸다.
 * 서버는 연결이 끊긴 것(EOF)을 감지해 남은 자원을 정리하므로 BYE를 생략해도 안전하다. */
void rc_die(const char* msg) {
    fprintf(stderr, "[remotecuda] fatal: %s\n", msg);
    exit(1);
}

static _Noreturn void rc_connection_die(const char *message)
{
    rc_metric_connection("FAILED");
    rc_die(message);
}

/* ---- 모니터 기록 ---- */

static uint64_t now_ns(clockid_t clock) {
    struct timespec ts;
    clock_gettime(clock, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* RCUDA_MONITOR가 있으면 datagram 소켓을 만든다. 실패하면 조용히 기록 없이 동작한다.
 * SOCK_NONBLOCK: 모니터 수신 버퍼가 차도 앱이 기다리지 않는다.
 * SOCK_CLOEXEC : 앱이 exec한 다른 프로그램에 소켓이 넘어가지 않는다. */
static void monitor_open_locked(void) {
    const char* path = getenv(RC_MONITOR_ENV);
    if (!path || !*path || strlen(path) >= sizeof g_mon_addr.sun_path) return;
    g_mon = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (g_mon < 0) return;
    memset(&g_mon_addr, 0, sizeof g_mon_addr);
    g_mon_addr.sun_family = AF_UNIX;
    memcpy(g_mon_addr.sun_path, path, strlen(path) + 1);
}

/* 기록 하나를 보낸다. 모니터가 꺼져 있거나 버퍼가 차면 그 기록은 버린다.
 * datagram 소켓은 연결이 없으므로 모니터가 종료돼도 SIGPIPE가 생기지 않는다.
 * 앱이 보는 errno가 바뀌지 않게 저장했다가 되돌린다. */
static rc_monitor_rec monitor_record(uint32_t op, const void* a, size_t na, const void* b, size_t nb,
                                int status, uint64_t bytes, uint64_t start, uint64_t dur) {
    rc_monitor_rec r;
    memset(&r, 0, sizeof r);
    r.pid = (uint32_t)getpid();
    r.op = op;
    r.status = status;
    r.bytes = bytes;
    r.start_ns = start;
    r.dur_ns = dur;
    if (op == OP_HELLO) {
        snprintf(r.name, sizeof r.name, "%s", monitor_endpoint);
    } else if (op == OP_REGISTER_FUNC && na >= 2 * sizeof(uint32_t)) {
        memcpy(&r.func_id, (const char*)a + sizeof(uint32_t), sizeof r.func_id); /* {module_id, func_id} */
        size_t n = nb ? nb - 1 : 0;                                              /* 이름 끝의 '\0' 제외 */
        if (n > sizeof r.name - 1) n = sizeof r.name - 1;
        memcpy(r.name, b, n);
    } else if (op == OP_LAUNCH && na >= sizeof(rc_launch_hdr)) {
        rc_launch_hdr lh;
        memcpy(&lh, a, sizeof lh);
        r.func_id = lh.func_id;
        snprintf(r.name, sizeof r.name, "<<<%llu,%llu>>>",
                 (unsigned long long)lh.grid[0] * lh.grid[1] * lh.grid[2],
                 (unsigned long long)lh.block[0] * lh.block[1] * lh.block[2]);
    }
    return r;
}

static void monitor_send_locked(const rc_monitor_rec *r)
{
    int saved_errno = errno;
    (void)sendto(g_mon, r, sizeof *r, MSG_DONTWAIT | MSG_NOSIGNAL, (struct sockaddr*)&g_mon_addr,
                 sizeof g_mon_addr);
    errno = saved_errno;
}

int rc_call_locked(uint32_t op, const void* a, size_t na, const void* b, size_t nb, void* out,
                   size_t out_cap, uint64_t* out_len) {
    uint64_t start = 0, t0 = 0;
    int metrics = rc_metric_enabled();
    if (metrics) rc_metric_start(op);
    if (metrics || g_mon >= 0)
        start = now_ns(CLOCK_REALTIME);  /* 화면에 보여 줄 시각 */
    if (metrics || g_mon >= 0) t0 = now_ns(CLOCK_MONOTONIC);
    rc_req_hdr h = {op, 0, (uint64_t)(na + nb)};
    if (rc_send_all(g_sock, &h, sizeof h) || (na && rc_send_all(g_sock, a, na)) ||
        (nb && rc_send_all(g_sock, b, nb)))
        rc_connection_die("send failed (server down?)");

    rc_resp_hdr r;
    if (rc_recv_all(g_sock, &r, sizeof r)) rc_connection_die("recv failed (server down?)");
    if (r.len > out_cap) rc_connection_die("response larger than expected");
    if (r.len && rc_recv_all(g_sock, out, r.len)) rc_connection_die("recv failed");
    if (out_len) *out_len = r.len;
    if (metrics || g_mon >= 0) {
        uint64_t elapsed = now_ns(CLOCK_MONOTONIC) - t0;
        rc_monitor_rec record = monitor_record(op, a, na, b, nb, r.status, na + nb + r.len, start, elapsed);
        if (g_mon >= 0) monitor_send_locked(&record);
        if (metrics) {
            /* H2D payload and D2H data exclude pointer fields and wire headers. */
            size_t bytes = op == OP_MEMCPY_H2D ? nb : op == OP_MEMCPY_D2H ? (size_t)r.len : 0;
            rc_metric_end(&record, na + nb + sizeof h, (size_t)r.len + sizeof r, bytes);
        }
    }
    return r.status;
}

/* RCUDA_SERVER를 host와 port로 나눈다. 없으면 127.0.0.1:RC_DEFAULT_PORT. */
static void parse_server(char* host, size_t host_cap, char* port, size_t port_cap) {
    snprintf(host, host_cap, "127.0.0.1");
    snprintf(port, port_cap, "%d", RC_DEFAULT_PORT);
    const char* env = getenv("RCUDA_SERVER");
    if (!env) return;
    const char* colon = strrchr(env, ':');
    size_t hlen = colon ? (size_t)(colon - env) : strlen(env);
    if (hlen >= host_cap) rc_connection_die("RCUDA_SERVER is too long");
    memcpy(host, env, hlen);
    host[hlen] = '\0';
    if (colon) snprintf(port, port_cap, "%s", colon + 1);
}

void rc_connect_locked(void) {
    if (g_sock >= 0) return;

    char host[256], port[16];
    parse_server(host, sizeof host, port, sizeof port);
    rc_metric_server(host, port);

    struct addrinfo hints, *res, *ai;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;      // IPv4든 IPv6든 상관없음
    hints.ai_socktype = SOCK_STREAM;  // TCP
    if (getaddrinfo(host, port, &hints, &res) != 0) rc_connection_die("getaddrinfo failed");
    for (ai = res; ai; ai = ai->ai_next) {
        int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        /* TCP 3-way handshake 는 connect() 안에서 커널이 처리한다 */
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) {
            g_sock = fd;
            break;
        }
        close(fd);
    }
    freeaddrinfo(res);
    if (g_sock < 0) rc_connection_die("cannot connect to server (check RCUDA_SERVER)");

    int one = 1; /* 작은 요청이 Nagle 알고리즘 때문에 지연되지 않게 */
    setsockopt(g_sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);

    snprintf(monitor_endpoint, sizeof monitor_endpoint, "%.69s:%s", host, port);
    monitor_open_locked(); /* HELLO부터 기록되도록 첫 요청 전에 연다 */

    uint32_t pid = (uint32_t)getpid();
    if (rc_call_locked(OP_HELLO, &pid, sizeof pid, NULL, 0, NULL, 0, NULL) != cudaSuccess)
        rc_connection_die("server rejected HELLO");
    rc_metric_connection("CONNECTED");
}

int rc_call(uint32_t op, const void* a, size_t na, const void* b, size_t nb, void* out,
            size_t out_cap, uint64_t* out_len) {
    rc_lock();
    rc_connect_locked(); /* 첫 CUDA 호출 때 자동 연결 */
    int st = rc_call_locked(op, a, na, b, nb, out, out_cap, out_len);
    rc_unlock();
    return st;
}

/* 7단계: 프로그램 종료 시 서버에 BYE를 보내고 연결을 닫는다. 실패해도 무시한다. */
__attribute__((destructor)) static void rc_fini(void) {
    if (pthread_mutex_trylock(&g_lock) != 0) return; /* rc_die 중이거나 다른 스레드가 통신 중 */
    if (g_sock >= 0) {
        rc_req_hdr h = {OP_BYE, 0, 0};
        rc_send_all(g_sock, &h, sizeof h);
        close(g_sock);
        g_sock = -1;
        rc_metric_connection("CLOSED");
    }
    if (g_mon >= 0) { /* BYE는 응답이 없으므로 시간 0으로 기록해 모니터에 종료를 알린다 */
        rc_monitor_rec record = monitor_record(OP_BYE, NULL, 0, NULL, 0, 0, 0, now_ns(CLOCK_REALTIME), 0);
        monitor_send_locked(&record);
        close(g_mon);
        g_mon = -1;
    }
    pthread_mutex_unlock(&g_lock);
}
