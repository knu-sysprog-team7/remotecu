// common.hpp — CUDA 예제 앱이 함께 쓰는 보조 함수
//
// 강의 예제(Massively Parallel Computing)의 common.hpp와 같은 이름·사용법을 따르되,
// 원격 실행 시험에 맞게 다시 작성했다.
//   - printArray: 원소가 6개 이하여도 배열 밖을 읽지 않음
//   - parseNum  : 1000, 512k, 4M, 1G 형식. 잘못된 값이면 -1
//   - CUDA_CHECK: 호출 하나의 결과를 검사 (강의 버전에는 없음)
#ifndef REMOTECU_TESTS_COMMON_HPP
#define REMOTECU_TESTS_COMMON_HPP

#include <cstdio>
#include <cstdlib>
#include <cuda_runtime.h>

// ---- 오류 검사 ----

// CUDA 호출 하나가 실패하면 위치를 출력하고 종료한다 (종료 코드 1)
#define CUDA_CHECK(call) do { \
        cudaError_t e_ = (call); \
        if (e_ != cudaSuccess) { \
            printf("cuda failure %d at %s:%d: %s\n", (int)e_, __FILE__, __LINE__, #call); \
            exit(1); \
        } \
    } while (0)

// 직전 커널 실행(<<<>>>)처럼 반환값이 없는 작업의 오류를 확인한다
#define CUDA_CHECK_ERROR() CUDA_CHECK(cudaGetLastError())

// ---- 준비 ----

// 빈 커널: 첫 실행의 초기화 비용이 시간 측정에 섞이지 않게 미리 한 번 실행한다
__global__ void kernel_warm_up(void) {}

inline void CUDA_WARM_UP(void) {
    CUDA_CHECK(cudaFree(0));
    kernel_warm_up<<<1, 1>>>();
    CUDA_CHECK_ERROR();
    CUDA_CHECK(cudaDeviceSynchronize());
}

// ---- 인자 ----

// argv[1]을 원소 수로 바꾼다. 인자가 없으면 num, 잘못된 값이면 -1.
// 예) 1000, 0x100, 512k, 4M, 1G (2G 미만)
inline int parseNum(int argc, const char* argv[], int num) {
    if (argc < 2) return num;
    char* end = nullptr;
    long long val = strtoll(argv[1], &end, 0);
    switch (*end) {
    case '\0': break;
    case 'k': case 'K': val <<= 10; end++; break;
    case 'm': case 'M': val <<= 20; end++; break;
    case 'g': case 'G': val <<= 30; end++; break;
    default: return -1;
    }
    if (end == argv[1] || *end != '\0' || val <= 0 || val > 0x7fffffff) return -1;
    return (int)val;
}

// ---- 값 채우기 ----

inline void setRand(int n, float* arr) {
    for (int i = 0; i < n; ++i) arr[i] = rand() / (float)RAND_MAX;  // [0.0, 1.0]
}

inline void setRand(int n, int* arr, int bound = RAND_MAX) {
    for (int i = 0; i < n; ++i) arr[i] = rand() % bound;
}

// ---- 출력 ----

// 앞 3개 . . . 뒤 3개 (6개 이하면 전부)
inline void printArray(int n, const float* arr) {
    if (n <= 6) {
        for (int i = 0; i < n; ++i) printf("%10.3f ", arr[i]);
    } else {
        for (int i = 0; i < 3; ++i) printf("%10.3f ", arr[i]);
        printf(". . . ");
        for (int i = n - 3; i < n; ++i) printf("%10.3f ", arr[i]);
    }
    printf("\n");
}

inline void printArray(int n, const int* arr) {
    if (n <= 6) {
        for (int i = 0; i < n; ++i) printf("%10d ", arr[i]);
    } else {
        for (int i = 0; i < 3; ++i) printf("%10d ", arr[i]);
        printf(". . . ");
        for (int i = n - 3; i < n; ++i) printf("%10d ", arr[i]);
    }
    printf("\n");
}

#endif
