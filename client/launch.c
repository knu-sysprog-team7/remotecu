/* launch.c — 커널 실행 (5단계)
 *
 * kernel<<<grid, block, shmem, stream>>>(args...) 는 컴파일되면
 *   __cudaPushCallConfiguration(grid, block, shmem, stream)
 *   → (stub 안에서) __cudaPopCallConfiguration(...)
 *   → cudaLaunchKernel(stub주소, grid, block, args, shmem, stream)
 * 순서로 호출된다. args 는 "각 인자를 가리키는 포인터들의 배열"이라 크기 정보가 없으므로,
 * 2단계에서 서버가 알려준 인자별 크기(registry.c의 커널 표)로 바이트를 이어붙여 보낸다.
 */
#include <stdlib.h>
#include <string.h>
#include "internal.h"

/* <<<>>> 설정은 Push와 Pop 사이에만 쓰이므로 스레드별로 하나만 저장한다. */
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
    (void)stream;   /* 프로토콜에 스트림 정보가 없어 모든 커널은 서버 세션의 스트림 하나에서 실행 */
    rc_lock();
    rc_connect_locked();

    const rc_func *f = rc_find_func_locked(func);
    if (!f) { rc_unlock(); return rc_ret(cudaErrorInvalidDeviceFunction); }

    size_t total = 0;
    for (uint32_t i = 0; i < f->nparams; i++) total += f->sizes[i];
    char *buf = (char *)malloc(total ? total : 1);
    if (!buf) rc_die("out of memory");
    size_t off = 0;
    for (uint32_t i = 0; i < f->nparams; i++) {
        memcpy(buf + off, args[i], f->sizes[i]);    /* 인자 값 복사 (포인터 인자는 서버 주소 값) */
        off += f->sizes[i];
    }

    rc_launch_hdr lh = { f->id, { grid.x, grid.y, grid.z }, { block.x, block.y, block.z },
                         (uint32_t)shmem, f->nparams };
    int st = rc_call_locked(OP_LAUNCH, &lh, sizeof lh, buf, total, NULL, 0, NULL);
    free(buf);
    rc_unlock();
    return rc_ret(st);
}

/* 최신 nvcc(CUDA 12.8+)는 커널 실행 코드를 다르게 만든다:
 *   __cudaGetKernel(&handle, stub주소)  → 처음 한 번 커널 핸들을 얻고
 *   __cudaLaunchKernel(handle, ...)      → 그 핸들로 실행
 * 핸들은 불투명 포인터이므로 stub 주소를 그대로 핸들로 돌려주면 위 cudaLaunchKernel 로 합칠 수 있다.
 * (구버전 경로는 nvcc 에 -D__NV_LEGACY_LAUNCH 를 주면 강제할 수도 있다.) */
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

/* _ptsz: --default-stream per-thread 로 빌드한 앱이 부르는 변형. 같은 경로로 처리한다. */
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
