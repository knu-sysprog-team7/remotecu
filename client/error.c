/* error.c — cudaGetLastError / cudaPeekAtLastError 용 마지막 오류 기록
 *
 * CUDA Runtime처럼 스레드마다 따로 기록한다(__thread).
 * 커널 실행(<<<>>>)은 반환값이 없어서, 앱은 cudaGetLastError로 실패 여부를 확인한다.
 */
#include "internal.h"

static __thread cudaError_t t_last_err = cudaSuccess;

cudaError_t rc_ret(int status)
{
    if (status != cudaSuccess) t_last_err = status;
    return status;
}

EXPORT cudaError_t cudaGetLastError(void)
{
    cudaError_t e = t_last_err;
    t_last_err = cudaSuccess;      /* Get은 읽고 지운다 */
    return e;
}

EXPORT cudaError_t cudaPeekAtLastError(void) { return t_last_err; }   /* Peek은 읽기만 */
