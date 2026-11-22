/* connection.c — 서버와의 연결, 요청-응답 1회, 종료 처리 (1단계, 7단계)
 *
 * 연결은 프로세스당 소켓 하나다. 처음 CUDA 호출이 들어올 때 연결한다(지연 연결).
 * nvcc가 만든 코드는 main() 전에 __cudaRegisterFatBinary를 부르므로 실제로는 그때 연결된다.
 * 접속할 서버는 환경변수 RCUDA_SERVER("host:port" 또는 "host")로 정한다.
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
#include <unistd.h>

#include "../common/io.h"
#include "internal.h"

static int g_sock = -1;                                    /* 서버와 연결된 소켓 하나 */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER; /* 요청-응답 쌍이 섞이지 않게 */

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

int rc_call_locked(uint32_t op, const void* a, size_t na, const void* b, size_t nb, void* out,
                   size_t out_cap, uint64_t* out_len) {
    rc_req_hdr h = {op, 0, (uint64_t)(na + nb)};
    if (rc_send_all(g_sock, &h, sizeof h) || (na && rc_send_all(g_sock, a, na)) ||
        (nb && rc_send_all(g_sock, b, nb)))
        rc_die("send failed (server down?)");

    rc_resp_hdr r;
    if (rc_recv_all(g_sock, &r, sizeof r)) rc_die("recv failed (server down?)");
    if (r.len > out_cap) rc_die("response larger than expected");
    if (r.len && rc_recv_all(g_sock, out, r.len)) rc_die("recv failed");
    if (out_len) *out_len = r.len;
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
    if (hlen >= host_cap) rc_die("RCUDA_SERVER is too long");
    memcpy(host, env, hlen);
    host[hlen] = '\0';
    if (colon) snprintf(port, port_cap, "%s", colon + 1);
}

void rc_connect_locked(void) {
    if (g_sock >= 0) return;

    char host[256], port[16];
    parse_server(host, sizeof host, port, sizeof port);

    struct addrinfo hints, *res, *ai;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;      // IPv4든 IPv6든 상관없음
    hints.ai_socktype = SOCK_STREAM;  // TCP
    if (getaddrinfo(host, port, &hints, &res) != 0) rc_die("getaddrinfo failed");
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
    if (g_sock < 0) rc_die("cannot connect to server (check RCUDA_SERVER)");

    int one = 1; /* 작은 요청이 Nagle 알고리즘 때문에 지연되지 않게 */
    setsockopt(g_sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);

    uint32_t pid = (uint32_t)getpid();
    if (rc_call_locked(OP_HELLO, &pid, sizeof pid, NULL, 0, NULL, 0, NULL) != cudaSuccess)
        rc_die("server rejected HELLO");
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
    }
    pthread_mutex_unlock(&g_lock);
}
