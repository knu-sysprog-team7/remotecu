// client_check.h — client 검증 앱이 함께 쓰는 확인 매크로
// 실패해도 멈추지 않고 끝까지 검사한 뒤, 실패 개수로 종료 코드를 정한다.
#ifndef CLIENT_CHECK_H
#define CLIENT_CHECK_H

#include <cstdio>
#include <cuda_runtime.h>

static int g_failures = 0;

// 조건이 참이어야 한다
#define EXPECT(cond, what) do { \
    if (!(cond)) { printf("  FAIL  %s (%s:%d)\n", what, __FILE__, __LINE__); g_failures++; } \
    else printf("  ok    %s\n", what); } while (0)

// CUDA 호출이 성공해야 한다
#define EXPECT_OK(call) do { cudaError_t e_ = (call); \
    if (e_ != cudaSuccess) { printf("  FAIL  %s -> error %d (%s:%d)\n", #call, (int)e_, __FILE__, __LINE__); g_failures++; } \
    else printf("  ok    %s\n", #call); } while (0)

// CUDA 호출이 실패해야 한다(어떤 오류 코드인지는 로컬과 원격이 다를 수 있어 묻지 않는다)
#define EXPECT_ERR(call) do { cudaError_t e_ = (call); \
    if (e_ == cudaSuccess) { printf("  FAIL  %s -> expected an error (%s:%d)\n", #call, __FILE__, __LINE__); g_failures++; } \
    else printf("  ok    %s -> error %d\n", #call, (int)e_); } while (0)

static int finish(const char *name)
{
    printf("%s: %s\n", name, g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}

#endif
