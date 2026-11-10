// vecadd.cu — 평범한 CUDA 프로그램. 원격 실행을 위해 코드를 바꿀 필요가 없다.
// 빌드: nvcc -cudart shared -o vecadd vecadd.cu
#include <cstdio>
#include <cstdlib>
#include <cuda_runtime.h>

__global__ void vec_add(const float *a, const float *b, float *c, int n)
{
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < n) c[i] = a[i] + b[i];
}

#define CHECK(x) do { cudaError_t e = (x); \
    if (e != cudaSuccess) { printf("%s failed: error %d\n", #x, (int)e); return 1; } } while (0)

int main()
{
    const int n = 1 << 20;
    const size_t bytes = n * sizeof(float);
    float *a = (float *)malloc(bytes), *b = (float *)malloc(bytes), *c = (float *)malloc(bytes);
    for (int i = 0; i < n; i++) { a[i] = (float)i; b[i] = 2.0f * i; }

    float *da, *db, *dc;
    CHECK(cudaMalloc(&da, bytes));                                  // 3단계
    CHECK(cudaMalloc(&db, bytes));
    CHECK(cudaMalloc(&dc, bytes));

    CHECK(cudaMemcpy(da, a, bytes, cudaMemcpyHostToDevice));        // 4단계
    CHECK(cudaMemcpy(db, b, bytes, cudaMemcpyHostToDevice));

    vec_add<<<(n + 255) / 256, 256>>>(da, db, dc, n);               // 5단계
    CHECK(cudaGetLastError());

    CHECK(cudaMemcpy(c, dc, bytes, cudaMemcpyDeviceToHost));        // 6단계

    int ok = 1;
    for (int i = 0; i < n; i++)
        if (c[i] != 3.0f * i) { printf("mismatch at %d: %f\n", i, c[i]); ok = 0; break; }

    CHECK(cudaFree(da));                                            // 7단계
    CHECK(cudaFree(db));
    CHECK(cudaFree(dc));
    free(a); free(b); free(c);

    printf(ok ? "PASS\n" : "FAIL\n");
    return ok ? 0 : 1;
}
