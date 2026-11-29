// client_kernels.cu — 커널 실행 검증: 여러 커널 등록, 다양한 인자 크기, 2·3차원 grid, 동적 shared memory
// 빌드: nvcc -cudart shared -o client_kernels client_kernels.cu
#include "client_check.h"

struct Params { char tag; double scale; int offset; };   // 값으로 넘기는 구조체 (24B, 정렬 패딩 포함)

// 인자 크기가 1, 2, 4, 8, 24, 8바이트로 모두 다르다
__global__ void mixed(char c, short s, int i, double d, Params p, double *out)
{
    out[0] = c + s + i + d + p.tag + p.scale * p.offset;
}

// 2차원 grid × 2차원 block: 각 칸에 자기 좌표를 기록
__global__ void grid2d(int *out, int width)
{
    int x = blockIdx.x * blockDim.x + threadIdx.x, y = blockIdx.y * blockDim.y + threadIdx.y;
    out[y * width + x] = y * 1000 + x;
}

// 3차원 grid: blockIdx.z 가 전달되는지 확인
__global__ void grid3d(int *out)
{
    int b = (blockIdx.z * gridDim.y + blockIdx.y) * gridDim.x + blockIdx.x;
    if (threadIdx.x == 0) out[b] = blockIdx.x + 10 * blockIdx.y + 100 * blockIdx.z;
}

// 동적 shared memory: <<<g, b, bytes>>> 의 bytes 가 전달되어야 동작
__global__ void block_sum(const int *in, int *out)
{
    extern __shared__ int buf[];
    buf[threadIdx.x] = in[blockIdx.x * blockDim.x + threadIdx.x];
    __syncthreads();
    for (int k = blockDim.x / 2; k > 0; k /= 2) {
        if (threadIdx.x < k) buf[threadIdx.x] += buf[threadIdx.x + k];
        __syncthreads();
    }
    if (threadIdx.x == 0) out[blockIdx.x] = buf[0];
}

// 실행 때 받은 동적 shared memory 크기를 그대로 기록한다.
// 크기가 0으로 잘못 전달돼도 위 block_sum은 우연히 맞을 수 있어서, 크기 자체를 확인한다.
__global__ void smem_size(unsigned *out)
{
    unsigned n;
    asm("mov.u32 %0, %%dynamic_smem_size;" : "=r"(n));
    *out = n;
}

int main()
{
    printf("[인자 크기가 다른 커널]\n");
    double *dd, hd = 0;
    EXPECT_OK(cudaMalloc(&dd, sizeof(double)));
    Params p = { 5, 0.5, 8 };
    mixed<<<1, 1>>>(1, 20, 300, 0.25, p, dd);
    EXPECT_OK(cudaGetLastError());
    EXPECT_OK(cudaMemcpy(&hd, dd, sizeof hd, cudaMemcpyDeviceToHost));
    EXPECT(hd == 1 + 20 + 300 + 0.25 + 5 + 0.5 * 8, "char/short/int/double/struct 인자가 모두 전달됨");

    printf("[2차원 grid]\n");
    const int w = 64, hgt = 32;
    int *d2, h2[w * hgt];
    EXPECT_OK(cudaMalloc(&d2, sizeof h2));
    grid2d<<<dim3(w / 16, hgt / 8), dim3(16, 8)>>>(d2, w);
    EXPECT_OK(cudaGetLastError());
    EXPECT_OK(cudaMemcpy(h2, d2, sizeof h2, cudaMemcpyDeviceToHost));
    bool ok = true;
    for (int y = 0; y < hgt; y++) for (int x = 0; x < w; x++) ok = ok && h2[y * w + x] == y * 1000 + x;
    EXPECT(ok, "모든 칸에 올바른 좌표");

    printf("[3차원 grid]\n");
    int *d3, h3[4 * 3 * 2];
    EXPECT_OK(cudaMalloc(&d3, sizeof h3));
    grid3d<<<dim3(4, 3, 2), 32>>>(d3);
    EXPECT_OK(cudaGetLastError());
    EXPECT_OK(cudaMemcpy(h3, d3, sizeof h3, cudaMemcpyDeviceToHost));
    ok = true;
    for (int z = 0; z < 2; z++) for (int y = 0; y < 3; y++) for (int x = 0; x < 4; x++)
        ok = ok && h3[(z * 3 + y) * 4 + x] == x + 10 * y + 100 * z;
    EXPECT(ok, "blockIdx.x/y/z가 모두 맞음");

    printf("[동적 shared memory]\n");
    const int blocks = 8, threads = 256;
    int *din, *dout, hin[blocks * threads], hout[blocks];
    for (int i = 0; i < blocks * threads; i++) hin[i] = i % 10;
    EXPECT_OK(cudaMalloc(&din, sizeof hin));
    EXPECT_OK(cudaMalloc(&dout, sizeof hout));
    EXPECT_OK(cudaMemcpy(din, hin, sizeof hin, cudaMemcpyHostToDevice));
    block_sum<<<blocks, threads, threads * sizeof(int)>>>(din, dout);
    EXPECT_OK(cudaGetLastError());
    EXPECT_OK(cudaMemcpy(hout, dout, sizeof hout, cudaMemcpyDeviceToHost));
    ok = true;
    for (int b = 0; b < blocks; b++) {
        int want = 0;
        for (int t = 0; t < threads; t++) want += hin[b * threads + t];
        ok = ok && hout[b] == want;
    }
    EXPECT(ok, "블록별 합이 맞음");
    unsigned *dsz, hsz = 0;
    EXPECT_OK(cudaMalloc(&dsz, sizeof hsz));
    smem_size<<<1, 1, 1234>>>(dsz);
    EXPECT_OK(cudaGetLastError());
    EXPECT_OK(cudaMemcpy(&hsz, dsz, sizeof hsz, cudaMemcpyDeviceToHost));
    EXPECT(hsz == 1234, "<<<1, 1, 1234>>>의 1234바이트가 커널까지 전달됨");
    EXPECT_OK(cudaFree(dsz));

    printf("[잘못된 실행 설정]\n");
    grid2d<<<1, 2048>>>(d2, w);                      // 블록당 최대 1024 스레드를 넘김
    EXPECT(cudaGetLastError() != cudaSuccess, "블록 크기 초과는 오류");
    grid2d<<<dim3(w / 16, hgt / 8), dim3(16, 8)>>>(d2, w);
    EXPECT_OK(cudaGetLastError());
    EXPECT_OK(cudaDeviceSynchronize());

    EXPECT_OK(cudaFree(dd)); EXPECT_OK(cudaFree(d2)); EXPECT_OK(cudaFree(d3));
    EXPECT_OK(cudaFree(din)); EXPECT_OK(cudaFree(dout));
    return finish("client_kernels");
}
