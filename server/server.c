/* server.c — 서버 데몬 (GPU 머신에서 실행)
 *
 * 빌드: gcc -O2 -Wall -I/usr/local/cuda/include -o rcuda-server server.c \
 *           -L/usr/local/cuda/lib64 -lcudart -lcuda -lpthread
 * 실행: ./rcuda-server [port]
 *
 * 구조: 클라이언트 하나당 스레드 하나. 각 스레드는 요청을 받아(서버 데몬)
 *       스케줄러 훅을 거쳐(sched_enter/exit) 실제 CUDA 호출로 실행한다(GPU 실행 엔진).
 * 요구: CUDA 12.4 이상 (커널 인자 크기를 알아내는 cuFuncGetParamInfo 사용)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <cuda.h>
#include <cuda_runtime_api.h>
#include "../protocol.h"

#define MAX_MODULES 64
#define MAX_ALLOCS  4096
#define MAX_PAYLOAD (8ULL << 30)   /* 요청 하나의 최대 크기(8GB), 비정상 요청 방어용 */

typedef struct {
    CUfunction fn;
    char name[96];                  /* 로그용(맹글링된 이름 앞부분) */
    uint32_t nparams;
    uint64_t sizes[RC_MAX_PARAMS];
} func_entry_t;

typedef struct {
    int fd, id;
    CUmodule modules[MAX_MODULES];
    uint32_t nmodules;
    func_entry_t funcs[RC_MAX_FUNCS];   /* 인덱스 = 클라이언트가 정한 func_id */
    void *allocs[MAX_ALLOCS];           /* 7단계 정리를 위해 할당 목록 추적 */
    int nallocs;
} client_t;

static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
#define LOG(c, ...) do {                                  \
        pthread_mutex_lock(&g_log_lock);                  \
        printf("[client %d] ", (c)->id);                  \
        printf(__VA_ARGS__);                              \
        printf("\n");                                     \
        fflush(stdout);                                   \
        pthread_mutex_unlock(&g_log_lock);                \
    } while (0)

/* ---------------- 스케줄러 훅 (역할 D가 채울 부분) ----------------
 * 모든 GPU 작업 직전/직후에 호출된다. 지금은 아무것도 하지 않으므로
 * 여러 클라이언트가 GPU를 자유롭게 공유한다(드라이버가 알아서 time-slicing).
 * 여기에 전역 큐(FIFO), 사용자별 GPU 시간·메모리 할당량, 우선순위 정책 등을 넣어 비교하면 된다. */
static void sched_enter(client_t *c, uint32_t op) { (void)c; (void)op; }
static void sched_exit(client_t *c, uint32_t op)  { (void)c; (void)op; }

static int reply(client_t *c, int status, const void *p, size_t n)
{
    rc_resp_hdr r = { status, 0, n };
    if (rc_send_all(c->fd, &r, sizeof r)) return -1;
    if (n && rc_send_all(c->fd, p, n)) return -1;
    return 0;
}

static int drv_err(client_t *c, const char *what, CUresult r)
{
    const char *name = NULL;
    cuGetErrorName(r, &name);
    LOG(c, "%s failed: %s", what, name ? name : "?");
    return cudaErrorUnknown;
}

static void track_alloc(client_t *c, void *p)
{
    if (c->nallocs < MAX_ALLOCS) c->allocs[c->nallocs++] = p;
}

static void untrack_alloc(client_t *c, void *p)
{
    for (int i = 0; i < c->nallocs; i++)
        if (c->allocs[i] == p) { c->allocs[i] = c->allocs[--c->nallocs]; return; }
}

#define NEED(n) do { if (h->len < (uint64_t)(n)) return reply(c, cudaErrorInvalidValue, NULL, 0) == 0; } while (0)

/* 요청 하나 처리. 연결을 계속 유지하면 1, 끊어야 하면 0 반환 */
static int handle(client_t *c, const rc_req_hdr *h, char *p)
{
    cudaError_t e;
    CUresult r;

    switch (h->op) {

    /* ---------- 1단계: 연결 ---------- */
    case OP_HELLO: {
        NEED(4);
        uint32_t pid; memcpy(&pid, p, 4);
        LOG(c, "HELLO (client pid %u)", pid);
        return reply(c, cudaSuccess, NULL, 0) == 0;
    }

    /* ---------- 2단계: 커널 코드 등록 ---------- */
    case OP_REGISTER_FATBIN: {
        if (c->nmodules >= MAX_MODULES) return reply(c, cudaErrorUnknown, NULL, 0) == 0;
        CUmodule m;
        if ((r = cuModuleLoadData(&m, p)) != CUDA_SUCCESS)
            return reply(c, drv_err(c, "cuModuleLoadData", r), NULL, 0) == 0;
        uint32_t id = c->nmodules;
        c->modules[c->nmodules++] = m;
        LOG(c, "REGISTER_FATBIN %llu bytes -> module %u", (unsigned long long)h->len, id);
        return reply(c, cudaSuccess, &id, sizeof id) == 0;
    }

    case OP_REGISTER_FUNC: {
        NEED(9);
        uint32_t mid, fid;
        memcpy(&mid, p, 4); memcpy(&fid, p + 4, 4);
        const char *name = p + 8;
        if (p[h->len - 1] != '\0' || mid >= c->nmodules || fid >= RC_MAX_FUNCS)
            return reply(c, cudaErrorInvalidValue, NULL, 0) == 0;

        func_entry_t *f = &c->funcs[fid];
        if ((r = cuModuleGetFunction(&f->fn, c->modules[mid], name)) != CUDA_SUCCESS)
            return reply(c, drv_err(c, "cuModuleGetFunction", r), NULL, 0) == 0;
        snprintf(f->name, sizeof f->name, "%s", name);

        /* 커널 인자 개수와 크기를 조회해 클라이언트에 알려준다 */
        f->nparams = 0;
        for (size_t i = 0; i < RC_MAX_PARAMS; i++) {
            size_t off, sz;
            if (cuFuncGetParamInfo(f->fn, i, &off, &sz) != CUDA_SUCCESS) break;
            f->sizes[f->nparams++] = sz;
        }
        struct { uint32_t nparams, pad; uint64_t sizes[RC_MAX_PARAMS]; } resp;
        resp.nparams = f->nparams; resp.pad = 0;
        memcpy(resp.sizes, f->sizes, sizeof(uint64_t) * f->nparams);
        LOG(c, "REGISTER_FUNC %s (%u params) -> func %u", f->name, f->nparams, fid);
        return reply(c, cudaSuccess, &resp, 8 + sizeof(uint64_t) * f->nparams) == 0;
    }

    /* ---------- 3단계: 메모리 할당 ---------- */
    case OP_MALLOC: {
        NEED(8);
        uint64_t size; memcpy(&size, p, 8);
        void *d = NULL;
        sched_enter(c, h->op);            /* 사용자별 메모리 할당량 검사를 넣을 자리 */
        e = cudaMalloc(&d, size);
        sched_exit(c, h->op);
        if (e == cudaSuccess) track_alloc(c, d);
        uint64_t ptr = (uintptr_t)d;
        LOG(c, "MALLOC %llu bytes -> %p (%s)", (unsigned long long)size, d, cudaGetErrorName(e));
        return reply(c, e, e == cudaSuccess ? &ptr : NULL, e == cudaSuccess ? sizeof ptr : 0) == 0;
    }

    /* ---------- 4단계: 입력 데이터 전송 ---------- */
    case OP_MEMCPY_H2D: {
        NEED(8);
        uint64_t dst; memcpy(&dst, p, 8);
        size_t n = h->len - 8;
        sched_enter(c, h->op);
        e = cudaMemcpy((void *)(uintptr_t)dst, p + 8, n, cudaMemcpyHostToDevice);
        sched_exit(c, h->op);
        LOG(c, "MEMCPY_H2D %zu bytes -> %p (%s)", n, (void *)(uintptr_t)dst, cudaGetErrorName(e));
        return reply(c, e, NULL, 0) == 0;
    }

    /* ---------- 5단계: 커널 실행 ---------- */
    case OP_LAUNCH: {
        NEED(sizeof(rc_launch_hdr));
        rc_launch_hdr lh; memcpy(&lh, p, sizeof lh);
        if (lh.func_id >= RC_MAX_FUNCS || !c->funcs[lh.func_id].fn)
            return reply(c, cudaErrorInvalidDeviceFunction, NULL, 0) == 0;
        func_entry_t *f = &c->funcs[lh.func_id];

        size_t total = 0, scratch = 0;
        for (uint32_t i = 0; i < f->nparams; i++) {
            total += f->sizes[i];
            scratch += (f->sizes[i] + 15) & ~(size_t)15;
        }
        if (lh.nparams != f->nparams || h->len - sizeof lh != total)
            return reply(c, cudaErrorInvalidValue, NULL, 0) == 0;

        /* 이어붙여 온 인자 바이트를 16바이트 정렬된 칸으로 나누고, 각 칸의 주소 배열을 만든다 */
        char *slots = (char *)malloc(scratch ? scratch : 1);
        void *params[RC_MAX_PARAMS];
        const char *src = p + sizeof lh;
        size_t so = 0;
        for (uint32_t i = 0; i < f->nparams; i++) {
            memcpy(slots + so, src, f->sizes[i]);
            params[i] = slots + so;
            src += f->sizes[i];
            so += (f->sizes[i] + 15) & ~(size_t)15;
        }

        sched_enter(c, h->op);            /* 커널 단위 스케줄링 정책이 들어갈 핵심 지점 */
        r = cuLaunchKernel(f->fn, lh.grid[0], lh.grid[1], lh.grid[2],
                           lh.block[0], lh.block[1], lh.block[2],
                           lh.shmem, NULL, params, NULL);
        sched_exit(c, h->op);
        free(slots);

        LOG(c, "LAUNCH %s <<<(%u,%u,%u),(%u,%u,%u)>>>", f->name,
            lh.grid[0], lh.grid[1], lh.grid[2], lh.block[0], lh.block[1], lh.block[2]);
        return reply(c, r == CUDA_SUCCESS ? cudaSuccess : drv_err(c, "cuLaunchKernel", r), NULL, 0) == 0;
    }

    /* ---------- 6단계: 결과 회수 ---------- */
    case OP_MEMCPY_D2H: {
        NEED(16);
        uint64_t a[2]; memcpy(a, p, sizeof a);
        void *buf = malloc(a[1] ? a[1] : 1);
        if (!buf) return reply(c, cudaErrorMemoryAllocation, NULL, 0) == 0;
        sched_enter(c, h->op);
        e = cudaMemcpy(buf, (void *)(uintptr_t)a[0], a[1], cudaMemcpyDeviceToHost);  /* 커널 완료를 기다린 뒤 복사 */
        sched_exit(c, h->op);
        LOG(c, "MEMCPY_D2H %llu bytes <- %p (%s)", (unsigned long long)a[1],
            (void *)(uintptr_t)a[0], cudaGetErrorName(e));
        int ok = reply(c, e, e == cudaSuccess ? buf : NULL, e == cudaSuccess ? a[1] : 0) == 0;
        free(buf);
        return ok;
    }

    /* ---------- 7단계: 해제와 종료 ---------- */
    case OP_FREE: {
        NEED(8);
        uint64_t ptr; memcpy(&ptr, p, 8);
        e = cudaFree((void *)(uintptr_t)ptr);
        if (e == cudaSuccess) untrack_alloc(c, (void *)(uintptr_t)ptr);
        LOG(c, "FREE %p (%s)", (void *)(uintptr_t)ptr, cudaGetErrorName(e));
        return reply(c, e, NULL, 0) == 0;
    }

    case OP_BYE:
        LOG(c, "BYE");
        return 0;

    /* ---------- 보조 ---------- */
    case OP_MEMCPY_D2D: {
        NEED(24);
        uint64_t a[3]; memcpy(a, p, sizeof a);
        sched_enter(c, h->op);
        e = cudaMemcpy((void *)(uintptr_t)a[0], (void *)(uintptr_t)a[1], a[2], cudaMemcpyDeviceToDevice);
        sched_exit(c, h->op);
        return reply(c, e, NULL, 0) == 0;
    }

    case OP_MEMSET: {
        NEED(24);
        uint64_t a[3]; memcpy(a, p, sizeof a);
        sched_enter(c, h->op);
        e = cudaMemset((void *)(uintptr_t)a[0], (int)a[2], a[1]);
        sched_exit(c, h->op);
        return reply(c, e, NULL, 0) == 0;
    }

    case OP_SYNC:
        /* 주의: 기기 전체를 동기화하므로 다른 클라이언트 작업까지 기다린다.
         * 클라이언트별 스트림으로 바꾸는 것이 확장 과제. */
        e = cudaDeviceSynchronize();
        return reply(c, e, NULL, 0) == 0;

    default:
        LOG(c, "unknown op %u", h->op);
        return reply(c, cudaErrorInvalidValue, NULL, 0) == 0;
    }
}

/* 7단계: 클라이언트가 정상 종료하든 비정상 종료하든, 남긴 자원을 모두 회수한다 */
static void cleanup(client_t *c)
{
    int leaked = c->nallocs;
    for (int i = 0; i < c->nallocs; i++) cudaFree(c->allocs[i]);
    for (uint32_t i = 0; i < c->nmodules; i++) cuModuleUnload(c->modules[i]);
    close(c->fd);
    LOG(c, "disconnected (freed %d leftover allocations)", leaked);
    free(c);
}

static void *client_main(void *arg)
{
    client_t *c = (client_t *)arg;

    /* primary context를 만들고 이 스레드에 바인딩한다.
     * 이후 Runtime API(cudaMalloc...)와 Driver API(cuModuleLoadData...)가 같은 context를 쓴다. */
    cudaSetDevice(0);
    cudaFree(0);

    for (;;) {
        rc_req_hdr h;
        if (rc_recv_all(c->fd, &h, sizeof h)) break;          /* 연결 끊김 */
        if (h.len > MAX_PAYLOAD) break;
        char *p = NULL;
        if (h.len) {
            p = (char *)malloc(h.len);
            if (!p || rc_recv_all(c->fd, p, h.len)) { free(p); break; }
        }
        int keep = handle(c, &h, p);
        free(p);
        if (!keep) break;
    }
    cleanup(c);
    return NULL;
}

int main(int argc, char **argv)
{
    int port = argc > 1 ? atoi(argv[1]) : RC_DEFAULT_PORT;

    /* 0단계: GPU 초기화 */
    if (cuInit(0) != CUDA_SUCCESS) { fprintf(stderr, "cuInit failed: no GPU or driver\n"); return 1; }
    struct cudaDeviceProp prop;
    if (cudaGetDeviceProperties(&prop, 0) != cudaSuccess) { fprintf(stderr, "no CUDA device\n"); return 1; }

    int ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);
    if (bind(ls, (struct sockaddr *)&addr, sizeof addr) < 0) { perror("bind"); return 1; }
    if (listen(ls, 16) < 0) { perror("listen"); return 1; }
    printf("rcuda-server: GPU 0 = %s, listening on port %d\n", prop.name, port);
    fflush(stdout);

    int next_id = 1;
    for (;;) {
        struct sockaddr_in cli;
        socklen_t cl = sizeof cli;
        int fd = accept(ls, (struct sockaddr *)&cli, &cl);
        if (fd < 0) continue;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);

        client_t *c = (client_t *)calloc(1, sizeof *c);
        if (!c) { close(fd); continue; }
        c->fd = fd;
        c->id = next_id++;
        LOG(c, "connected from %s:%d", inet_ntoa(cli.sin_addr), ntohs(cli.sin_port));

        pthread_t t;
        if (pthread_create(&t, NULL, client_main, c) != 0) { close(fd); free(c); continue; }
        pthread_detach(t);
    }
}
