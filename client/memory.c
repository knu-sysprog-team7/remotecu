/* memory.c — GPU 메모리 할당·복사·해제 (3, 4, 6, 7단계)
 *
 * 서버 GPU의 주소(devptr)를 그대로 앱에 돌려준다. 앱은 이 값을 포인터로 들고 있다가
 * cudaMemcpy나 커널 인자로 다시 넘기고, 클라이언트는 그 값을 서버로 보낸다.
 * 클라이언트 쪽에서는 이 주소를 절대 역참조하지 않는다(클라이언트 메모리가 아님).
 *
 * 할당 표: cudaMalloc으로 받은 (주소, 크기)를 기록해 두고, 복사·memset 전에 범위가
 * 할당 하나 안에 들어가는지 먼저 검사한다. common/io.h는 1MB보다 큰 복사를 1MB 조각
 * 요청들로 나누는데, 서버는 조각마다 따로 검사하므로 바로 뒤에 붙은 다른 할당까지
 * 넘어가는 복사를 막지 못한다. 그래서 나누기 전에 전체 범위를 여기서 확인한다.
 * 다른 세션의 메모리 보호는 여전히 서버의 검사가 맡는다.
 */
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include "internal.h"

typedef struct { uint64_t base, size; } rc_alloc;

static pthread_mutex_t g_alloc_lock = PTHREAD_MUTEX_INITIALIZER;
static rc_alloc *g_allocs;
static size_t g_nallocs, g_alloc_cap;

static void alloc_add(uint64_t base, uint64_t size)
{
    pthread_mutex_lock(&g_alloc_lock);
    if (g_nallocs == g_alloc_cap) {
        size_t cap = g_alloc_cap ? g_alloc_cap * 2 : 64;
        rc_alloc *p = (rc_alloc *)realloc(g_allocs, cap * sizeof *p);
        if (!p) rc_die("out of memory");
        g_allocs = p;
        g_alloc_cap = cap;
    }
    g_allocs[g_nallocs++] = (rc_alloc){ base, size };
    pthread_mutex_unlock(&g_alloc_lock);
}

static void alloc_remove(uint64_t base)
{
    pthread_mutex_lock(&g_alloc_lock);
    for (size_t i = 0; i < g_nallocs; i++)
        if (g_allocs[i].base == base) { g_allocs[i] = g_allocs[--g_nallocs]; break; }
    pthread_mutex_unlock(&g_alloc_lock);
}

/* [ptr, ptr+count)가 할당 하나 안에 있으면 1. 서버의 rc_resource_contains와 같은 규칙:
 * 크기 0 연산은 NULL이나 할당 끝 바로 다음 주소도 허용하고, ptr+count는 계산하지 않는다(넘침 방지). */
static int alloc_contains(uint64_t ptr, uint64_t count)
{
    if (!ptr && !count) return 1;
    int ok = 0;
    pthread_mutex_lock(&g_alloc_lock);
    for (size_t i = 0; i < g_nallocs && !ok; i++) {
        const rc_alloc *a = &g_allocs[i];
        if (ptr >= a->base) {
            uint64_t offset = ptr - a->base;
            ok = offset <= a->size && count <= a->size - offset;
        }
    }
    pthread_mutex_unlock(&g_alloc_lock);
    return ok;
}

/* 3단계 */
EXPORT cudaError_t cudaMalloc(void **devPtr, size_t size)
{
    uint64_t sz = size, ptr = 0;
    int st = rc_call(OP_MALLOC, &sz, sizeof sz, NULL, 0, &ptr, sizeof ptr, NULL);
    if (st == cudaSuccess) {
        *devPtr = (void *)(uintptr_t)ptr;
        if (ptr) alloc_add(ptr, sz);        /* 크기 0 할당은 NULL이라 기록하지 않는다 */
    }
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
        if (!alloc_contains(d, count)) return rc_ret(cudaErrorInvalidValue);
        return rc_ret(rc_call(OP_MEMCPY_H2D, &d, sizeof d, src, count, NULL, 0, NULL));
    }
    case cudaMemcpyDeviceToHost: {          /* 서버 GPU → 내 메모리 (결과 회수) */
        uint64_t a[2] = { (uintptr_t)src, count };
        if (!alloc_contains(a[0], count)) return rc_ret(cudaErrorInvalidValue);
        return rc_ret(rc_call(OP_MEMCPY_D2H, a, sizeof a, NULL, 0, dst, count, NULL));
    }
    case cudaMemcpyDeviceToDevice: {
        uint64_t a[3] = { (uintptr_t)dst, (uintptr_t)src, count };
        if (!alloc_contains(a[0], count) || !alloc_contains(a[1], count))
            return rc_ret(cudaErrorInvalidValue);
        return rc_ret(rc_call(OP_MEMCPY_D2D, a, sizeof a, NULL, 0, NULL, 0, NULL));
    }
    default:                                /* cudaMemcpyDefault(포인터 종류 자동 추론)는 미지원 */
        return rc_ret(cudaErrorInvalidValue);
    }
}

EXPORT cudaError_t cudaMemset(void *devPtr, int value, size_t count)
{
    uint64_t a[3] = { (uintptr_t)devPtr, count, (uint64_t)(uint32_t)value };
    if (!alloc_contains(a[0], count)) return rc_ret(cudaErrorInvalidValue);
    return rc_ret(rc_call(OP_MEMSET, a, sizeof a, NULL, 0, NULL, 0, NULL));
}

/* 7단계 */
EXPORT cudaError_t cudaFree(void *devPtr)
{
    if (!devPtr) return cudaSuccess;        /* cudaFree(0) 은 흔한 초기화 관용구 */
    uint64_t p = (uintptr_t)devPtr;
    int st = rc_call(OP_FREE, &p, sizeof p, NULL, 0, NULL, 0, NULL);
    if (st == cudaSuccess) alloc_remove(p);
    return rc_ret(st);
}
