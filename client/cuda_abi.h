/* cuda_abi.h — CUDA 헤더 없이 클라이언트를 빌드하기 위한 최소 정의
 *
 * 클라이언트 머신에는 CUDA Toolkit이 없으므로 cuda_runtime_api.h를 쓰지 않는다.
 * 대신 앱과 주고받는 타입·상수만 같은 값(ABI)으로 직접 정의한다.
 * 값이 틀리면 앱이 결과를 잘못 해석하므로, 새 상수는 반드시
 * /usr/local/cuda/include/driver_types.h 에서 확인하고 추가한다.
 */
#ifndef RC_CUDA_ABI_H
#define RC_CUDA_ABI_H

typedef int cudaError_t;
#define cudaSuccess                    0
#define cudaErrorInvalidValue          1
#define cudaErrorInvalidDeviceFunction 98
#define cudaErrorInvalidDevice         101

enum { cudaMemcpyHostToHost = 0, cudaMemcpyHostToDevice = 1,
       cudaMemcpyDeviceToHost = 2, cudaMemcpyDeviceToDevice = 3, cudaMemcpyDefault = 4 };

typedef struct { unsigned int x, y, z; } dim3;
typedef void *cudaStream_t;
typedef void *cudaKernel_t;

/* 앱이 부를 CUDA 함수만 .so 밖으로 공개한다. 나머지 rc_* 내부 함수는
 * -fvisibility=hidden 으로 숨겨 앱의 같은 이름 함수와 충돌하지 않게 한다. */
#define EXPORT __attribute__((visibility("default")))

#endif
