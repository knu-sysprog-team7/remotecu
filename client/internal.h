/* internal.h — 클라이언트 파일들이 서로 공유하는 내부 함수·자료구조
 *
 * 파일 구성 (모두 합쳐 libremotecuda.so 하나가 된다)
 *   connection.c : 서버 연결, 요청-응답 1회(rc_call), 종료 시 BYE      — 1단계, 7단계
 *   registry.c   : fatbin·커널 등록, 커널 표(host 주소 → func_id)      — 2단계
 *   memory.c     : cudaMalloc / cudaMemcpy / cudaMemset / cudaFree    — 3, 4, 6, 7단계
 *   launch.c     : <<<>>> 실행 설정 저장, cudaLaunchKernel 계열        — 5단계
 *   device.c     : cudaDeviceSynchronize 등 장치 관련 보조 API
 *   error.c      : cudaGetLastError 용 스레드별 마지막 오류
 */
#ifndef RC_CLIENT_INTERNAL_H
#define RC_CLIENT_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include "../protocol.h"
#include "cuda_abi.h"

/* ---- connection.c ---- */
/* 복구할 수 없는 오류(서버 끊김 등): 메시지를 출력하고 프로세스를 끝낸다. */
void rc_die(const char *msg) __attribute__((noreturn));
/* 연결·요청 전송·응답 수신을 한 번에 묶는 잠금. 요청-응답 쌍이 다른 스레드와 섞이지 않게 한다. */
void rc_lock(void);
void rc_unlock(void);
/* 잠금을 잡은 상태에서 호출. 처음 호출이면 서버에 연결하고 HELLO를 보낸다(지연 연결). */
void rc_connect_locked(void);
/* 잠금을 잡은 상태에서 요청 하나를 보내고 응답 하나를 받는다.
 * payload는 a, b 두 조각을 이어 보낸다(헤더와 큰 데이터 버퍼를 따로 복사하지 않으려고).
 * 반환값: 서버가 보낸 status(cudaError_t). */
int rc_call_locked(uint32_t op, const void *a, size_t na, const void *b, size_t nb,
                   void *out, size_t out_cap, uint64_t *out_len);
/* 잠금·연결·요청을 한 번에 처리하는 편의 함수. */
int rc_call(uint32_t op, const void *a, size_t na, const void *b, size_t nb,
            void *out, size_t out_cap, uint64_t *out_len);

/* ---- error.c ---- */
/* 실패한 status를 스레드별 마지막 오류로 기록하고 그대로 돌려준다. */
cudaError_t rc_ret(int status);

/* ---- registry.c ---- */
typedef struct {
    const void *host_fun;            /* 앱이 cudaLaunchKernel 에 넘기는 stub 주소 */
    uint32_t id;                     /* 서버와 약속한 func_id */
    uint32_t nparams;
    uint64_t sizes[RC_MAX_PARAMS];   /* 서버가 알려준 인자별 크기 */
} rc_func;
/* 잠금을 잡은 상태에서 호출. 등록되지 않은 주소면 NULL. */
const rc_func *rc_find_func_locked(const void *host_fun);

/* ---- launch.c ---- */
cudaError_t cudaLaunchKernel(const void *func, dim3 grid, dim3 block, void **args,
                             size_t shmem, cudaStream_t stream);

/* ---- device.c ---- */
cudaError_t cudaDeviceSynchronize(void);

#endif
