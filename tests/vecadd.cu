// vecadd.cu — 평범한 CUDA 프로그램. 원격 실행을 위해 코드를 바꿀 필요가 없다.
// 같은 덧셈을 CPU와 GPU로 각각 계산해 시간과 결과를 보여 주고, 두 결과가 모두 같은지 검사한다.
// 빌드: nvcc -cudart shared -o vecadd vecadd.cu
// 실행: ./vecadd [원소 수]   예) ./vecadd 4M   (k, M, G 단위 사용 가능, 기본 8M)
//   원격 실행 시 서버 제한: 배열 하나 64MB 미만, 세 배열 합 256MB 이하 → 원소 수 약 16M 미만
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
using namespace std::chrono;

#include "common.hpp"

int N = 8 * 1024 * 1024;  // 8M elements: may be updated with parseNum()

float* ptrA;  // host memory (main memory)
float* ptrB;  // host memory (main memory)
float* ptrC;  // host memory: CPU result
float* ptrG;  // host memory: GPU result received from the device

float* devPtrA;  // device memory (graphics memory)
float* devPtrB;  // device memory (graphics memory)
float* devPtrC;  // device memory (graphics memory)

// CPU kernel function
__host__ void kernel_cpu_vec_add(int idx, float* C, const float* A, const float* B) {
    int i = idx;
    C[i] = A[i] + B[i];
}

// GPU kernel function
__global__ void kernel_vec_add(float* C, const float* A, const float* B, const int N) {
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < N) {
        C[i] = A[i] + B[i];
    }
}

int main(int argc, const char* argv[]) {
    srand(12345);  // identical inputs for local and remote benchmarks
    N = parseNum(argc, argv, N);
    if (N < 0) {
        printf("usage: %s [원소 수]   예) 1000, 512k, 4M, 1G (2G 미만)\n", argv[0]);
        return 2;
    }
    const size_t bytes = (size_t)N * sizeof(float);
    printf("N = %d (배열당 %.1f MB)\n", N, bytes / 1048576.0);

    // CPU part: set values
    printf("generating %d random numbers: ", N);
    fflush(stdout);
    ptrA = (float*)malloc(bytes);
    ptrB = (float*)malloc(bytes);
    ptrC = (float*)malloc(bytes);
    ptrG = (float*)malloc(bytes);
    if (!ptrA || !ptrB || !ptrC || !ptrG) { printf("host malloc failed\n"); return 1; }
    setRand(N, ptrA);
    setRand(N, ptrB);
    printf("done\n");
    printf("A[%d] = ", N);
    printArray(N, ptrA);
    printf("B[%d] = ", N);
    printArray(N, ptrB);
    fflush(stdout);

    // CPU kernel
    steady_clock::time_point start = steady_clock::now();
    for (int i = 0; i < N; ++i) {
        kernel_cpu_vec_add(i, ptrC, ptrA, ptrB);
    }
    steady_clock::time_point end = steady_clock::now();
    printf("CPU kernel: elapsed time = %.3f msec\n", duration_cast<microseconds>(end - start).count() / 1000.0);
    printf("CPU's C[%d] = ", N);
    printArray(N, ptrC);

    // GPU part: warm up
    CUDA_WARM_UP();

    // GPU part: memory allocation                                       (3단계)
    CUDA_CHECK(cudaMalloc((void**)&devPtrA, bytes));
    CUDA_CHECK(cudaMalloc((void**)&devPtrB, bytes));
    CUDA_CHECK(cudaMalloc((void**)&devPtrC, bytes));

    // host to device copy                                               (4단계)
    CUDA_CHECK(cudaMemcpy(devPtrA, ptrA, bytes, cudaMemcpyHostToDevice));  // devPtrA <- ptrA
    CUDA_CHECK(cudaMemcpy(devPtrB, ptrB, bytes, cudaMemcpyHostToDevice));  // devPtrB <- ptrB

    // kernel action                                                     (5단계)
    start = steady_clock::now();
    dim3 dimBlock(1024, 1, 1);
    dim3 dimGrid((N + dimBlock.x - 1) / dimBlock.x, 1, 1);
    kernel_vec_add<<<dimGrid, dimBlock>>>(devPtrC, devPtrA, devPtrB, N);
    CUDA_CHECK_ERROR();
    CUDA_CHECK(cudaDeviceSynchronize());
    end = steady_clock::now();
    printf("GPU kernel: elapsed time = %.3f msec\n", duration_cast<microseconds>(end - start).count() / 1000.0);

    // device to host copy                                               (6단계)
    CUDA_CHECK(cudaMemcpy(ptrG, devPtrC, bytes, cudaMemcpyDeviceToHost));  // ptrG <- devPtrC
    printf("GPU's C[%d] = ", N);
    printArray(N, ptrG);

    // check: GPU 결과 전체가 CPU 결과와 같은지
    int ok = 1;
    for (int i = 0; i < N; ++i) {
        if (ptrG[i] != ptrC[i]) {
            printf("mismatch at %d: CPU %f, GPU %f\n", i, ptrC[i], ptrG[i]);
            ok = 0;
            break;
        }
    }

    // done                                                              (7단계)
    CUDA_CHECK(cudaFree(devPtrA));
    CUDA_CHECK(cudaFree(devPtrB));
    CUDA_CHECK(cudaFree(devPtrC));
    free(ptrA); free(ptrB); free(ptrC); free(ptrG);

    printf("%s: GPU 결과 %d개가 CPU 결과와 %s\n", ok ? "PASS" : "FAIL", N, ok ? "모두 같음" : "다름");
    return ok ? 0 : 1;
}
