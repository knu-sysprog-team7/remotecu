#include <chrono>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <cuda_runtime.h>

#define CUDA_CHECK(call)                                                   \
    do {                                                                   \
        cudaError_t status = (call);                                       \
        if (status != cudaSuccess) {                                       \
            fprintf(stderr, "FAIL: %s: %s\n", #call,                        \
                    cudaGetErrorString(status));                           \
            return 1;                                                      \
        }                                                                  \
    } while (0)

__global__ void add_range(float *out, const float *a, const float *b,
                          int first)
{
    int i = first + blockIdx.x * blockDim.x + threadIdx.x;
    out[i] = a[i] + b[i];
}

__global__ void matmul(float *out, const float *a, const float *b, int n)
{
    int row = blockIdx.y * blockDim.y + threadIdx.y;
    int col = blockIdx.x * blockDim.x + threadIdx.x;

    float sum = 0.0f;
    for (int k = 0; k < n; k++) {
        sum += a[row * n + k] * b[k * n + col];
    }
    out[row * n + col] = sum;
}

int main(int argc, char **argv)
{
    if (argc != 2 ||
        (strcmp(argv[1], "vecadd") != 0 &&
         strcmp(argv[1], "split") != 0 &&
         strcmp(argv[1], "matmul") != 0)) {
        fprintf(stderr, "Usage: %s vecadd|split|matmul\n", argv[0]);
        return 1;
    }

    const int use_matmul = strcmp(argv[1], "matmul") == 0;
    const int launches = strcmp(argv[1], "split") == 0 ? 100 : 1;
    const int side = 1024;
    const int threads = 256;
    const int count = use_matmul ? side * side : (1 << 23);
    const size_t bytes = (size_t)count * sizeof(float);

    float *a = (float *)malloc(bytes);
    float *b = (float *)malloc(bytes);
    float *out = (float *)malloc(bytes);
    if (!a || !b || !out) {
        fprintf(stderr, "FAIL: host allocation\n");
        free(a);
        free(b);
        free(out);
        return 1;
    }

    for (int i = 0; i < count; i++) {
        if (use_matmul) {
            a[i] = (float)(1 + (i / side) % 7);
            b[i] = (float)(1 + (i % side) % 5);
        } else {
            a[i] = (float)(i % 97);
            b[i] = (float)(i % 53);
        }
    }

    float *da, *db, *dout;
    CUDA_CHECK(cudaMalloc((void **)&da, bytes));
    CUDA_CHECK(cudaMalloc((void **)&db, bytes));
    CUDA_CHECK(cudaMalloc((void **)&dout, bytes));
    CUDA_CHECK(cudaMemcpy(da, a, bytes, cudaMemcpyHostToDevice));
    CUDA_CHECK(cudaMemcpy(db, b, bytes, cudaMemcpyHostToDevice));

    const auto start = std::chrono::steady_clock::now();

    if (use_matmul) {
        dim3 block(16, 16);
        dim3 grid(side / 16, side / 16);
        matmul<<<grid, block>>>(dout, da, db, side);
    } else {
        // 8,388,608개 원소를 256개씩 처리하는 블록 단위로 나눈다.
        const int blocks = count / threads;
        for (int part = 0; part < launches; part++) {
            const int first = part * blocks / launches;
            const int end = (part + 1) * blocks / launches;
            add_range<<<end - first, threads>>>(dout, da, db,
                                                first * threads);
        }
    }

    CUDA_CHECK(cudaGetLastError());
    CUDA_CHECK(cudaDeviceSynchronize());
    const auto end = std::chrono::steady_clock::now();

    CUDA_CHECK(cudaMemcpy(out, dout, bytes, cudaMemcpyDeviceToHost));

    int ok = 1;
    for (int i = 0; i < count; i++) {
        // matmul의 각 내적에서 side개의 항이 모두 같은 값을 가진다.
        const float expected = use_matmul ? side * a[i] * b[i]
                                          : a[i] + b[i];
        if (out[i] != expected) {
            fprintf(stderr, "FAIL: index %d, expected %.0f, got %.0f\n",
                    i, expected, out[i]);
            ok = 0;
            break;
        }
    }

    CUDA_CHECK(cudaFree(dout));
    CUDA_CHECK(cudaFree(db));
    CUDA_CHECK(cudaFree(da));
    free(out);
    free(b);
    free(a);

    const double kernel_ms =
        std::chrono::duration<double, std::milli>(end - start).count();
    printf("GPU kernel: elapsed time = %.6f msec\n", kernel_ms);

    if (ok) {
        printf("PASS: workload=%s, kernel_launches=%d, checked=%d\n",
               argv[1], launches, count);
    }
    return ok ? 0 : 1;
}