// client_threads.cu — 한 프로세스의 여러 스레드가 동시에 CUDA를 호출해도 요청·응답이 섞이지 않는지 검증
// 빌드: nvcc -cudart shared -o client_threads client_threads.cu
#include <pthread.h>
#include "client_check.h"

#define THREADS 8
#define ROUNDS  50
#define N       4096

__global__ void add(int *v, int k, int n)
{
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < n) v[i] += k;
}

static int errors[THREADS];

// 스레드마다 다른 값과 다른 <<<>>> 설정을 써서, 섞이면 결과가 틀리게 만든다
static void *work(void *arg)
{
    int id = (int)(long)arg, *h = new int[N];
    for (int r = 0; r < ROUNDS; r++) {
        int *d = nullptr, k = id * 1000 + r, block = 32 << (id % 4);   // 32, 64, 128, 256
        for (int i = 0; i < N; i++) h[i] = i;
        if (cudaMalloc(&d, N * sizeof(int)) != cudaSuccess) { errors[id]++; continue; }
        cudaMemcpy(d, h, N * sizeof(int), cudaMemcpyHostToDevice);
        add<<<(N + block - 1) / block, block>>>(d, k, N);
        if (cudaGetLastError() != cudaSuccess) errors[id]++;
        cudaMemcpy(h, d, N * sizeof(int), cudaMemcpyDeviceToHost);
        for (int i = 0; i < N; i++) if (h[i] != i + k) { errors[id]++; break; }
        if (cudaFree(d) != cudaSuccess) errors[id]++;
    }
    delete[] h;
    return nullptr;
}

int main()
{
    printf("[%d 스레드 × %d 회: 할당 → 복사 → 커널 → 회수 → 해제]\n", THREADS, ROUNDS);
    pthread_t t[THREADS];
    for (long i = 0; i < THREADS; i++) pthread_create(&t[i], nullptr, work, (void *)i);
    for (int i = 0; i < THREADS; i++) pthread_join(t[i], nullptr);
    int total = 0;
    for (int i = 0; i < THREADS; i++) total += errors[i];
    EXPECT(total == 0, "모든 스레드가 자기 결과를 정확히 받음");
    if (total) printf("  틀린 회차 수: %d\n", total);
    return finish("client_threads");
}
