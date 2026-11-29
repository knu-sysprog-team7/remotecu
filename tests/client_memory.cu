// client_memory.cu — 메모리 API 검증: 할당, 세 방향 복사, memset, 해제, 오류 처리
// 빌드: nvcc -cudart shared -o client_memory client_memory.cu
#include <cstring>
#include "client_check.h"

int main()
{
    const size_t n = 1 << 20;                       // 1MB
    unsigned char *h = new unsigned char[n], *r = new unsigned char[n];
    for (size_t i = 0; i < n; i++) h[i] = (unsigned char)(i * 7 + 3);

    printf("[할당과 왕복 복사]\n");
    unsigned char *a = nullptr, *b = nullptr;
    EXPECT_OK(cudaMalloc(&a, n));
    EXPECT_OK(cudaMalloc(&b, n));
    EXPECT(a && b && a != b, "서로 다른 GPU 주소를 받음");
    EXPECT_OK(cudaMemcpy(a, h, n, cudaMemcpyHostToDevice));
    EXPECT_OK(cudaMemcpy(r, a, n, cudaMemcpyDeviceToHost));
    EXPECT(memcmp(h, r, n) == 0, "H2D 후 D2H 내용이 같음");

    printf("[GPU 안 복사와 주소 계산]\n");
    EXPECT_OK(cudaMemcpy(b, a, n, cudaMemcpyDeviceToDevice));
    memset(r, 0, n);
    EXPECT_OK(cudaMemcpy(r, b, n, cudaMemcpyDeviceToHost));
    EXPECT(memcmp(h, r, n) == 0, "D2D 결과가 원본과 같음");
    unsigned char part[16];
    EXPECT_OK(cudaMemcpy(part, a + 1000, sizeof part, cudaMemcpyDeviceToHost));
    EXPECT(memcmp(part, h + 1000, sizeof part) == 0, "할당 영역 중간(a + 1000)에서 읽기");

    printf("[memset]\n");
    EXPECT_OK(cudaMemset(a, 0x5A, n));
    EXPECT_OK(cudaMemcpy(r, a, n, cudaMemcpyDeviceToHost));
    bool all = true;
    for (size_t i = 0; i < n; i++) all = all && r[i] == 0x5A;
    EXPECT(all, "전체가 0x5A");
    EXPECT_OK(cudaMemset(a, -1, 8));                // int -1 의 하위 바이트 = 0xFF
    EXPECT_OK(cudaMemcpy(part, a, 8, cudaMemcpyDeviceToHost));
    EXPECT(part[0] == 0xFF && part[7] == 0xFF, "value -1은 0xFF로 채움");

    printf("[크기 0과 NULL]\n");
    void *z = (void *)0x1;
    EXPECT_OK(cudaMalloc(&z, 0));
    EXPECT(z == nullptr, "크기 0 할당은 NULL");
    EXPECT_OK(cudaFree(nullptr));
    EXPECT_OK(cudaMemcpy(r, h, 64, cudaMemcpyHostToHost));
    EXPECT(memcmp(r, h, 64) == 0, "H2H는 일반 메모리 복사");

    printf("[오류 처리]\n");
    EXPECT_ERR(cudaMemcpy(r, a, n + 1, cudaMemcpyDeviceToHost));   // 할당 크기 초과
    EXPECT(cudaGetLastError() != cudaSuccess, "cudaGetLastError가 직전 오류를 돌려줌");
    EXPECT(cudaGetLastError() == cudaSuccess, "한 번 읽으면 지워짐");
    EXPECT_OK(cudaFree(b));
    EXPECT_ERR(cudaFree(b));                                         // 두 번 해제
    (void)cudaGetLastError();

    printf("[오류 뒤에도 계속 사용 가능]\n");
    EXPECT_OK(cudaMemcpy(a, h, n, cudaMemcpyHostToDevice));
    EXPECT_OK(cudaMemcpy(r, a, n, cudaMemcpyDeviceToHost));
    EXPECT(memcmp(h, r, n) == 0, "오류 뒤 복사도 정상");
    EXPECT_OK(cudaFree(a));

    delete[] h; delete[] r;
    return finish("client_memory");
}
