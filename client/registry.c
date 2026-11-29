/* registry.c — 커널 코드 등록 (2단계)
 *
 * nvcc 가 만든 코드는 main() 이전의 정적 초기화에서 아래 함수들을 호출한다.
 *   __cudaRegisterFatBinary  : GPU 코드 묶음(fatbin) 등록 → 서버가 cuModuleLoadData
 *   __cudaRegisterFunction   : 커널 하나 등록 (호스트 쪽 stub 주소 ↔ 디바이스 함수 이름)
 * 서버는 커널 인자 크기를 알려 주고, 클라이언트는 이를 커널 표에 저장했다가 launch.c에서 쓴다.
 */
#include <stdlib.h>
#include <string.h>
#include "internal.h"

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

typedef struct { uint32_t module_id; } module_handle_t;   /* 앱에 돌려주는 핸들 */

/* 커널 표. 인덱스 = func_id. 쓰기·읽기 모두 connection.c의 잠금 안에서 한다. */
static rc_func g_funcs[RC_MAX_FUNCS];
static uint32_t g_nfuncs;

const rc_func *rc_find_func_locked(const void *host_fun)
{
    for (uint32_t i = 0; i < g_nfuncs; i++)
        if (g_funcs[i].host_fun == host_fun) return &g_funcs[i];
    return NULL;
}

EXPORT void **__cudaRegisterFatBinary(void *fatCubin)
{
    const fatbin_wrapper_t *w = (const fatbin_wrapper_t *)fatCubin;
    if (w->magic != FATBINWRAPPER_MAGIC) rc_die("unknown fatbin wrapper format");
    const fatbin_header_t *fh = (const fatbin_header_t *)w->data;
    if (fh->magic != FATBIN_MAGIC) rc_die("unknown fatbin header format");
    size_t size = (size_t)fh->header_size + fh->fat_size;

    module_handle_t *mh = (module_handle_t *)malloc(sizeof *mh);
    if (!mh) rc_die("out of memory");
    int st = rc_call(OP_REGISTER_FATBIN, fh, size, NULL, 0,
                     &mh->module_id, sizeof mh->module_id, NULL);
    if (st != cudaSuccess) rc_die("server failed to load module (GPU arch mismatch?)");
    return (void **)mh;
}

EXPORT void __cudaRegisterFatBinaryEnd(void **fatCubinHandle) { (void)fatCubinHandle; }

/* 서버 쪽 모듈은 세션이 끝날 때 서버가 해제한다. 여기서는 핸들 메모리만 돌려준다. */
EXPORT void __cudaUnregisterFatBinary(void **fatCubinHandle) { free(fatCubinHandle); }

EXPORT void __cudaRegisterFunction(void **fatCubinHandle, const char *hostFun, char *deviceFun,
                                   const char *deviceName, int thread_limit, void *tid, void *bid,
                                   dim3 *bDim, dim3 *gDim, int *wSize)
{
    (void)deviceFun; (void)thread_limit; (void)tid; (void)bid; (void)bDim; (void)gDim; (void)wSize;
    module_handle_t *mh = (module_handle_t *)fatCubinHandle;

    rc_lock();
    rc_connect_locked();
    if (g_nfuncs >= RC_MAX_FUNCS) rc_die("too many kernels");
    uint32_t id = g_nfuncs;
    uint32_t ids[2] = { mh->module_id, id };
    struct { uint32_t nparams, pad; uint64_t sizes[RC_MAX_PARAMS]; } resp;
    int st = rc_call_locked(OP_REGISTER_FUNC, ids, sizeof ids, deviceName, strlen(deviceName) + 1,
                            &resp, sizeof resp, NULL);
    if (st != cudaSuccess) rc_die("server could not find kernel");
    if (resp.nparams > RC_MAX_PARAMS) rc_die("server reported too many kernel parameters");

    rc_func *f = &g_funcs[id];
    f->host_fun = hostFun;
    f->id = id;
    f->nparams = resp.nparams;
    memcpy(f->sizes, resp.sizes, sizeof(uint64_t) * resp.nparams);
    g_nfuncs++;                       /* 표에 다 채운 뒤에 개수를 늘린다 */
    rc_unlock();
}

/* __device__ / __constant__ 전역 변수는 아직 지원하지 않는다(서버에 OP가 없음). */
EXPORT void __cudaRegisterVar(void **h, char *hostVar, char *deviceAddress, const char *deviceName,
                              int ext, size_t size, int constant, int global)
{
    (void)h; (void)hostVar; (void)deviceAddress; (void)deviceName;
    (void)ext; (void)size; (void)constant; (void)global;
    rc_die("__device__ / __constant__ variables are not supported yet");
}
