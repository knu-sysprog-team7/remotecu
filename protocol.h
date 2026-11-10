/* protocol.h — 클라이언트와 서버가 공유하는 통신 규약
 *
 * 모든 메시지 = 고정 크기 헤더 + 가변 길이 payload
 *   요청: rc_req_hdr  { op, len }     + payload(len 바이트)
 *   응답: rc_resp_hdr { status, len } + payload(len 바이트)
 * status 는 cudaError_t 값(0 = 성공)을 그대로 쓴다.
 * 양쪽 모두 x86_64 리틀엔디언이라고 가정한다(바이트 순서 변환 없음).
 */
#ifndef RC_PROTOCOL_H
#define RC_PROTOCOL_H

#include <stdint.h>
#include <stddef.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/socket.h>

#define RC_DEFAULT_PORT 9999
#define RC_MAX_PARAMS   64      /* 커널 하나가 가질 수 있는 최대 인자 수 */
#define RC_MAX_FUNCS    1024    /* 클라이언트 하나가 등록할 수 있는 최대 커널 수 */

enum rc_op {
    OP_HELLO = 1,        /* 1단계: payload = uint32 pid                              */
    OP_REGISTER_FATBIN,  /* 2단계: payload = fatbin 바이트 → 응답 uint32 module_id     */
    OP_REGISTER_FUNC,    /* 2단계: payload = uint32 module_id, uint32 func_id, 이름\0  */
                         /*        → 응답 uint32 nparams, uint32 pad, uint64 sizes[]   */
    OP_MALLOC,           /* 3단계: payload = uint64 size → 응답 uint64 devptr          */
    OP_MEMCPY_H2D,       /* 4단계: payload = uint64 dst, 데이터 바이트                  */
    OP_LAUNCH,           /* 5단계: payload = rc_launch_hdr, 인자 바이트(순서대로 이어붙임) */
    OP_MEMCPY_D2H,       /* 6단계: payload = uint64 src, uint64 count → 응답 데이터     */
    OP_FREE,             /* 7단계: payload = uint64 devptr                             */
    OP_BYE,              /* 7단계: 응답 없음, 서버가 남은 자원 정리                      */
    OP_MEMCPY_D2D,       /* 보조: payload = uint64 dst, uint64 src, uint64 count        */
    OP_MEMSET,           /* 보조: payload = uint64 ptr, uint64 count, uint64 value      */
    OP_SYNC,             /* 보조: cudaDeviceSynchronize                                */
};

typedef struct { uint32_t op;     uint32_t reserved; uint64_t len; } rc_req_hdr;
typedef struct { int32_t  status; uint32_t reserved; uint64_t len; } rc_resp_hdr;

typedef struct {
    uint32_t func_id;
    uint32_t grid[3];
    uint32_t block[3];
    uint32_t shmem;
    uint32_t nparams;
} rc_launch_hdr;

/* send()/recv()는 요청한 바이트를 한 번에 다 처리한다는 보장이 없으므로 반복한다. */
static inline int rc_send_all(int fd, const void *buf, size_t n)
{
    const char *p = (const char *)buf;
    while (n > 0) {
        ssize_t k = send(fd, p, n, MSG_NOSIGNAL);
        if (k < 0) { if (errno == EINTR) continue; return -1; }
        p += k; n -= (size_t)k;
    }
    return 0;
}

static inline int rc_recv_all(int fd, void *buf, size_t n)
{
    char *p = (char *)buf;
    while (n > 0) {
        ssize_t k = recv(fd, p, n, 0);
        if (k == 0) return -1;                       /* 상대가 연결을 닫음 */
        if (k < 0) { if (errno == EINTR) continue; return -1; }
        p += k; n -= (size_t)k;
    }
    return 0;
}

#endif
