/* memory.c — GPU 메모리 할당·복사·해제 (3, 4, 6, 7단계)
 *
 * 서버 GPU의 주소(devptr)를 그대로 앱에 돌려준다. 앱은 이 값을 포인터로 들고 있다가
 * cudaMemcpy나 커널 인자로 다시 넘기고, 클라이언트는 그 값을 서버로 보낸다.
 * 클라이언트 쪽에서는 이 주소를 절대 역참조하지 않는다(클라이언트 메모리가 아님).
 */
#include <string.h>
#include "internal.h"

/* 3단계 */
EXPORT cudaError_t cudaMalloc(void **devPtr, size_t size)
{
    uint64_t sz = size, ptr = 0;
    int st = rc_call(OP_MALLOC, &sz, sizeof sz, NULL, 0, &ptr, sizeof ptr, NULL);
    if (st == cudaSuccess) *devPtr = (void *)(uintptr_t)ptr;
    return rc_ret(st);
}

/* 4단계(H→D)와 6단계(D→H) */
EXPORT cudaError_t cudaMemcpy(void *dst, const void *src, size_t count, int kind)
{
    switch (kind) {
    case cudaMemcpyHostToHost:
        memcpy(dst, src, count);
        return cudaSuccess;
    case cudaMemcpyHostToDevice: {          /* 내 메모리 → 서버 GPU */
        uint64_t d = (uintptr_t)dst;
        return rc_ret(rc_call(OP_MEMCPY_H2D, &d, sizeof d, src, count, NULL, 0, NULL));
    }
    case cudaMemcpyDeviceToHost: {          /* 서버 GPU → 내 메모리 (결과 회수) */
        uint64_t a[2] = { (uintptr_t)src, count };
        return rc_ret(rc_call(OP_MEMCPY_D2H, a, sizeof a, NULL, 0, dst, count, NULL));
    }
    case cudaMemcpyDeviceToDevice: {
        uint64_t a[3] = { (uintptr_t)dst, (uintptr_t)src, count };
        return rc_ret(rc_call(OP_MEMCPY_D2D, a, sizeof a, NULL, 0, NULL, 0, NULL));
    }
    default:                                /* cudaMemcpyDefault(포인터 종류 자동 추론)는 미지원 */
        return rc_ret(cudaErrorInvalidValue);
    }
}

EXPORT cudaError_t cudaMemset(void *devPtr, int value, size_t count)
{
    uint64_t a[3] = { (uintptr_t)devPtr, count, (uint64_t)(uint32_t)value };
    return rc_ret(rc_call(OP_MEMSET, a, sizeof a, NULL, 0, NULL, 0, NULL));
}

/* 7단계 */
EXPORT cudaError_t cudaFree(void *devPtr)
{
    if (!devPtr) return cudaSuccess;        /* cudaFree(0) 은 흔한 초기화 관용구 */
    uint64_t p = (uintptr_t)devPtr;
    return rc_ret(rc_call(OP_FREE, &p, sizeof p, NULL, 0, NULL, 0, NULL));
}
