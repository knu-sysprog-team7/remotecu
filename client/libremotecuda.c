/* libremotecuda.c — 클라이언트 가로채기 계층 (GPU 없는 머신에서 사용)
 *
 * 빌드: gcc -O2 -Wall -shared -fPIC -o libremotecuda.so libremotecuda.c -lpthread
 * 실행: RCUDA_SERVER=서버IP:9999 LD_PRELOAD=./libremotecuda.so ./vecadd
 *
 * 원리: 이 라이브러리가 libcudart.so 보다 먼저 로드되므로, 앱이 부르는
 *       cudaMalloc / cudaMemcpy / cudaLaunchKernel ... 이 진짜 CUDA 대신
 *       아래 함수들로 연결된다. 각 함수는 요청을 소켓으로 서버에 보낸다.
 * 전제: 앱은 `nvcc -cudart shared` 로 빌드되어 있어야 한다(정적 링크면 가로챌 수 없음).
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include "../protocol.h"
#include "../common/io.h"

/* ---- CUDA 헤더 없이 컴파일하기 위한 최소 정의 (ABI는 cuda_runtime_api.h와 동일) ---- */
typedef int cudaError_t;
#define cudaSuccess                    0
#define cudaErrorInvalidValue          1
#define cudaErrorInvalidDeviceFunction 98
#define cudaErrorInvalidDevice         101
enum { cudaMemcpyHostToHost = 0, cudaMemcpyHostToDevice = 1,
       cudaMemcpyDeviceToHost = 2, cudaMemcpyDeviceToDevice = 3, cudaMemcpyDefault = 4 };
typedef struct { unsigned int x, y, z; } dim3;
typedef void *cudaStream_t;

#define EXPORT __attribute__((visibility("default")))

static int g_sock = -1;                                   /* 서버와 연결된 소켓 하나 */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER; /* 요청-응답 쌍이 섞이지 않게 */
static __thread cudaError_t t_last_err = cudaSuccess;     /* cudaGetLastError 용 */

static void die(const char *msg)
{
    fprintf(stderr, "[remotecuda] fatal: %s\n", msg);
    exit(1);
}

static cudaError_t ret(int st)
{
    if (st != cudaSuccess) t_last_err = st;
    return st;
}

/* 요청 하나를 보내고 응답 하나를 받는다. payload는 두 조각(a, b)으로 나눠 보낼 수 있어
 * 헤더와 큰 데이터 버퍼를 따로 복사하지 않아도 된다. g_lock 을 잡은 상태에서 호출. */
static int call_locked(uint32_t op, const void *a, size_t na, const void *b, size_t nb,
                       void *out, size_t out_cap, uint64_t *out_len)
{
    rc_req_hdr h = { op, 0, (uint64_t)(na + nb) };
    if (rc_send_all(g_sock, &h, sizeof h) ||
        (na && rc_send_all(g_sock, a, na)) ||
        (nb && rc_send_all(g_sock, b, nb)))
        die("send failed (server down?)");

    rc_resp_hdr r;
    if (rc_recv_all(g_sock, &r, sizeof r)) die("recv failed (server down?)");
    if (r.len > out_cap) die("response larger than expected");
    if (r.len && rc_recv_all(g_sock, out, r.len)) die("recv failed");
    if (out_len) *out_len = r.len;
    return r.status;
}

/* ================= 1단계: 연결 ================= */
static void connect_locked(void)
{
    if (g_sock >= 0) return;

    char host[256] = "127.0.0.1", port[16];
    snprintf(port, sizeof port, "%d", RC_DEFAULT_PORT);
    const char *env = getenv("RCUDA_SERVER");            /* "host:port" 또는 "host" */
    if (env) {
        const char *colon = strrchr(env, ':');
        size_t hlen = colon ? (size_t)(colon - env) : strlen(env);
        if (hlen >= sizeof host) die("RCUDA_SERVER is too long");
        memcpy(host, env, hlen);
        host[hlen] = '\0';
        if (colon) snprintf(port, sizeof port, "%s", colon + 1);
    }

    struct addrinfo hints, *res, *ai;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &res) != 0) die("getaddrinfo failed");
    for (ai = res; ai; ai = ai->ai_next) {
        int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        /* TCP 3-way handshake 는 connect() 안에서 커널이 처리한다 */
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) { g_sock = fd; break; }
        close(fd);
    }
    freeaddrinfo(res);
    if (g_sock < 0) die("cannot connect to server (check RCUDA_SERVER)");

    int one = 1;   /* 작은 요청이 Nagle 알고리즘 때문에 지연되지 않게 */
    setsockopt(g_sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);

    uint32_t pid = (uint32_t)getpid();
    if (call_locked(OP_HELLO, &pid, sizeof pid, NULL, 0, NULL, 0, NULL) != cudaSuccess)
        die("server rejected HELLO");
}

static int call(uint32_t op, const void *a, size_t na, const void *b, size_t nb,
                void *out, size_t out_cap, uint64_t *out_len)
{
    pthread_mutex_lock(&g_lock);
    connect_locked();                                    /* 첫 CUDA 호출 때 자동 연결 */
    int st = call_locked(op, a, na, b, nb, out, out_cap, out_len);
    pthread_mutex_unlock(&g_lock);
    return st;
}

/* ================= 2단계: 커널 코드 등록 =================
 * nvcc 가 만든 코드는 main() 이전의 정적 초기화에서 아래 함수들을 호출한다.
 *   __cudaRegisterFatBinary  : GPU 코드 묶음(fatbin) 등록
 *   __cudaRegisterFunction   : 커널 하나 등록 (호스트 쪽 stub 주소 ↔ 디바이스 함수 이름)
 */
#define FATBINWRAPPER_MAGIC 0x466243b1u
#define FATBIN_MAGIC        0xBA55ED50u

typedef struct {              /* nvcc 가 실행 파일에 넣어두는 wrapper */
    uint32_t magic;
    uint32_t version;
    const void *data;         /* fatbin 헤더를 가리킴 */
    void *filename_or_fatbins;
} fatbin_wrapper_t;

typedef struct {              /* fatbin 자체의 헤더: 전체 크기 = header_size + fat_size */
    uint32_t magic;
    uint16_t version;
    uint16_t header_size;
    uint64_t fat_size;
} fatbin_header_t;

typedef struct { uint32_t module_id; } module_handle_t;

typedef struct {
    const void *host_fun;     /* 앱이 cudaLaunchKernel 에 넘기는 주소 */
    uint32_t nparams;
    uint64_t sizes[RC_MAX_PARAMS];  /* 서버가 알려준 인자별 크기 */
} func_entry_t;

static func_entry_t g_funcs[RC_MAX_FUNCS];   /* 인덱스 = func_id */
static uint32_t g_nfuncs;

EXPORT void **__cudaRegisterFatBinary(void *fatCubin)
{
    const fatbin_wrapper_t *w = (const fatbin_wrapper_t *)fatCubin;
    if (w->magic != FATBINWRAPPER_MAGIC) die("unknown fatbin wrapper format");
    const fatbin_header_t *fh = (const fatbin_header_t *)w->data;
    if (fh->magic != FATBIN_MAGIC) die("unknown fatbin header format");
    size_t size = (size_t)fh->header_size + fh->fat_size;

    module_handle_t *mh = (module_handle_t *)malloc(sizeof *mh);
    if (!mh) die("out of memory");
    int st = call(OP_REGISTER_FATBIN, fh, size, NULL, 0, &mh->module_id, sizeof mh->module_id, NULL);
    if (st != cudaSuccess) die("server failed to load module (GPU arch mismatch?)");
    return (void **)mh;
}

EXPORT void __cudaRegisterFatBinaryEnd(void **fatCubinHandle) { (void)fatCubinHandle; }

EXPORT void __cudaUnregisterFatBinary(void **fatCubinHandle) { free(fatCubinHandle); }

EXPORT void __cudaRegisterFunction(void **fatCubinHandle, const char *hostFun, char *deviceFun,
                                   const char *deviceName, int thread_limit, void *tid, void *bid,
                                   dim3 *bDim, dim3 *gDim, int *wSize)
{
    (void)deviceFun; (void)thread_limit; (void)tid; (void)bid; (void)bDim; (void)gDim; (void)wSize;
    module_handle_t *mh = (module_handle_t *)fatCubinHandle;

    pthread_mutex_lock(&g_lock);
    connect_locked();
    if (g_nfuncs >= RC_MAX_FUNCS) die("too many kernels");
    uint32_t id = g_nfuncs++;
    uint32_t ids[2] = { mh->module_id, id };
    struct { uint32_t nparams, pad; uint64_t sizes[RC_MAX_PARAMS]; } resp;
    int st = call_locked(OP_REGISTER_FUNC, ids, sizeof ids, deviceName, strlen(deviceName) + 1,
                         &resp, sizeof resp, NULL);
    if (st != cudaSuccess) die("server could not find kernel");
    g_funcs[id].host_fun = hostFun;
    g_funcs[id].nparams = resp.nparams;
    memcpy(g_funcs[id].sizes, resp.sizes, sizeof(uint64_t) * resp.nparams);
    pthread_mutex_unlock(&g_lock);
}

/* __device__ 전역 변수는 MVP 범위 밖 */
EXPORT void __cudaRegisterVar(void **h, char *hostVar, char *deviceAddress, const char *deviceName,
                              int ext, size_t size, int constant, int global)
{
    (void)h; (void)hostVar; (void)deviceAddress; (void)deviceName;
    (void)ext; (void)size; (void)constant; (void)global;
    die("__device__ / __constant__ variables are not supported yet");
}

/* ================= 3단계: 메모리 할당 ================= */
EXPORT cudaError_t cudaMalloc(void **devPtr, size_t size)
{
    uint64_t sz = size, ptr = 0;
    int st = call(OP_MALLOC, &sz, sizeof sz, NULL, 0, &ptr, sizeof ptr, NULL);
    if (st == cudaSuccess) *devPtr = (void *)(uintptr_t)ptr;   /* 서버 GPU 주소를 그대로 돌려줌 */
    return ret(st);
}

/* ================= 4단계 / 6단계: 데이터 전송 ================= */
EXPORT cudaError_t cudaMemcpy(void *dst, const void *src, size_t count, int kind)
{
    switch (kind) {
    case cudaMemcpyHostToHost:
        memcpy(dst, src, count);
        return cudaSuccess;
    case cudaMemcpyHostToDevice: {          /* 4단계: 내 메모리 → 서버 GPU */
        uint64_t d = (uintptr_t)dst;
        return ret(call(OP_MEMCPY_H2D, &d, sizeof d, src, count, NULL, 0, NULL));
    }
    case cudaMemcpyDeviceToHost: {          /* 6단계: 서버 GPU → 내 메모리 (결과 회수) */
        uint64_t a[2] = { (uintptr_t)src, count };
        return ret(call(OP_MEMCPY_D2H, a, sizeof a, NULL, 0, dst, count, NULL));
    }
    case cudaMemcpyDeviceToDevice: {
        uint64_t a[3] = { (uintptr_t)dst, (uintptr_t)src, count };
        return ret(call(OP_MEMCPY_D2D, a, sizeof a, NULL, 0, NULL, 0, NULL));
    }
    default:                                /* cudaMemcpyDefault(포인터 종류 자동 추론)는 미지원 */
        return ret(cudaErrorInvalidValue);
    }
}

EXPORT cudaError_t cudaMemset(void *devPtr, int value, size_t count)
{
    uint64_t a[3] = { (uintptr_t)devPtr, count, (uint64_t)(uint32_t)value };
    return ret(call(OP_MEMSET, a, sizeof a, NULL, 0, NULL, 0, NULL));
}

/* ================= 5단계: 커널 실행 =================
 * kernel<<<grid, block, shmem, stream>>>(args...) 는 컴파일되면
 *   __cudaPushCallConfiguration(grid, block, shmem, stream)
 *   → (stub 안에서) __cudaPopCallConfiguration(...)
 *   → cudaLaunchKernel(stub주소, grid, block, args, shmem, stream)
 * 순서로 호출된다. args 는 "각 인자를 가리키는 포인터들의 배열"이라 크기 정보가 없으므로,
 * 2단계에서 서버가 알려준 인자별 크기로 바이트를 이어붙여 보낸다.
 */
static __thread struct { dim3 grid, block; size_t shmem; void *stream; } t_cfg;

EXPORT unsigned __cudaPushCallConfiguration(dim3 grid, dim3 block, size_t shmem, void *stream)
{
    t_cfg.grid = grid; t_cfg.block = block; t_cfg.shmem = shmem; t_cfg.stream = stream;
    return 0;
}

EXPORT cudaError_t __cudaPopCallConfiguration(dim3 *grid, dim3 *block, size_t *shmem, void *stream)
{
    *grid = t_cfg.grid; *block = t_cfg.block; *shmem = t_cfg.shmem;
    *(void **)stream = t_cfg.stream;
    return cudaSuccess;
}

EXPORT cudaError_t cudaLaunchKernel(const void *func, dim3 grid, dim3 block, void **args,
                                    size_t shmem, cudaStream_t stream)
{
    (void)stream;   /* MVP: 모든 커널은 서버의 기본 스트림에서 실행 */
    pthread_mutex_lock(&g_lock);
    connect_locked();

    func_entry_t *f = NULL;
    uint32_t id;
    for (id = 0; id < g_nfuncs; id++)
        if (g_funcs[id].host_fun == func) { f = &g_funcs[id]; break; }
    if (!f) { pthread_mutex_unlock(&g_lock); return ret(cudaErrorInvalidDeviceFunction); }

    size_t total = 0;
    for (uint32_t i = 0; i < f->nparams; i++) total += f->sizes[i];
    char *buf = (char *)malloc(total ? total : 1);
    if (!buf) die("out of memory");
    size_t off = 0;
    for (uint32_t i = 0; i < f->nparams; i++) {
        memcpy(buf + off, args[i], f->sizes[i]);    /* 인자 값 복사 (포인터 인자는 서버 주소 값) */
        off += f->sizes[i];
    }

    rc_launch_hdr lh = { id, { grid.x, grid.y, grid.z }, { block.x, block.y, block.z },
                         (uint32_t)shmem, f->nparams };
    int st = call_locked(OP_LAUNCH, &lh, sizeof lh, buf, total, NULL, 0, NULL);
    free(buf);
    pthread_mutex_unlock(&g_lock);
    return ret(st);
}

/* 최신 nvcc(CUDA 12.8+)는 커널 실행 코드를 다르게 만든다:
 *   __cudaGetKernel(&handle, stub주소)  → 처음 한 번 커널 핸들을 얻고
 *   __cudaLaunchKernel(handle, ...)      → 그 핸들로 실행
 * 핸들은 불투명 포인터이므로 stub 주소를 그대로 핸들로 돌려주면 위 cudaLaunchKernel 로 합칠 수 있다.
 * (구버전 경로는 nvcc 에 -D__NV_LEGACY_LAUNCH 를 주면 강제할 수도 있다.) */
typedef void *cudaKernel_t;

EXPORT cudaError_t __cudaGetKernel(cudaKernel_t *kernel, const void *entryFuncAddr)
{
    *kernel = (cudaKernel_t)entryFuncAddr;
    return cudaSuccess;
}

EXPORT cudaError_t __cudaLaunchKernel(cudaKernel_t kernel, dim3 grid, dim3 block, void **args,
                                      size_t shmem, cudaStream_t stream)
{
    return cudaLaunchKernel(kernel, grid, block, args, shmem, stream);
}

EXPORT cudaError_t __cudaLaunchKernel_ptsz(cudaKernel_t kernel, dim3 grid, dim3 block, void **args,
                                           size_t shmem, cudaStream_t stream)
{
    return cudaLaunchKernel(kernel, grid, block, args, shmem, stream);
}

EXPORT cudaError_t cudaLaunchKernel_ptsz(const void *func, dim3 grid, dim3 block, void **args,
                                         size_t shmem, cudaStream_t stream)
{
    return cudaLaunchKernel(func, grid, block, args, shmem, stream);
}

/* ================= 7단계: 해제와 종료 ================= */
EXPORT cudaError_t cudaFree(void *devPtr)
{
    if (!devPtr) return cudaSuccess;                /* cudaFree(0) 은 흔한 초기화 관용구 */
    uint64_t p = (uintptr_t)devPtr;
    return ret(call(OP_FREE, &p, sizeof p, NULL, 0, NULL, 0, NULL));
}

__attribute__((destructor)) static void rc_fini(void)
{
    /* 프로그램 종료 시 서버에 알리고 연결을 닫는다. 실패해도 무시(서버가 끊김을 감지해 정리함). */
    pthread_mutex_lock(&g_lock);
    if (g_sock >= 0) {
        rc_req_hdr h = { OP_BYE, 0, 0 };
        rc_send_all(g_sock, &h, sizeof h);
        close(g_sock);
        g_sock = -1;
    }
    pthread_mutex_unlock(&g_lock);
}

/* ================= 보조 API ================= */
EXPORT cudaError_t cudaDeviceSynchronize(void)
{
    return ret(call(OP_SYNC, NULL, 0, NULL, 0, NULL, 0, NULL));
}

EXPORT cudaError_t cudaGetLastError(void)
{
    cudaError_t e = t_last_err;
    t_last_err = cudaSuccess;
    return e;
}

EXPORT cudaError_t cudaPeekAtLastError(void) { return t_last_err; }

EXPORT cudaError_t cudaGetDeviceCount(int *count) { *count = 1; return cudaSuccess; }

EXPORT cudaError_t cudaSetDevice(int device)
{
    return device == 0 ? cudaSuccess : ret(cudaErrorInvalidDevice);
}

EXPORT cudaError_t cudaDeviceReset(void) { return cudaDeviceSynchronize(); }
