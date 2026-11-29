/* device.c — 장치 관련 보조 API
 *
 * 클라이언트에서 보이는 GPU는 "서버 GPU 하나"뿐이므로 장치 개수는 항상 1, 번호는 0만 허용한다.
 */
#include "internal.h"

EXPORT cudaError_t cudaDeviceSynchronize(void)
{
    /* 서버는 이 세션의 스트림만 기다린다(다른 클라이언트의 작업은 기다리지 않음). */
    return rc_ret(rc_call(OP_SYNC, NULL, 0, NULL, 0, NULL, 0, NULL));
}

EXPORT cudaError_t cudaGetDeviceCount(int *count) { *count = 1; return cudaSuccess; }

EXPORT cudaError_t cudaSetDevice(int device)
{
    return device == 0 ? cudaSuccess : rc_ret(cudaErrorInvalidDevice);
}

/* 서버 자원은 연결이 끊길 때 정리되므로, 여기서는 남은 작업이 끝나기만 기다린다. */
EXPORT cudaError_t cudaDeviceReset(void) { return cudaDeviceSynchronize(); }
