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
    OP_STATS,            /* 모니터 포트 전용: payload 없음 → 응답 rc_stats_hdr, rc_session_stat[] */
    OP_EVENTS,           /* 모니터 포트 전용: payload = uint64 since → 응답 rc_events_hdr, rc_event[] */
    OP_MONITOR_DETAIL,   /* 모니터 포트 전용: 요청 수와 FIFO 순서 */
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

/* OP_STATS 응답 = rc_stats_hdr + rc_session_stat[nsessions].
 * CUDA 클라이언트 포트는 OP_STATS를 받지 않는다. 서버의 모니터 포트(127.0.0.1)만 받는다. */
/* CLOSED: 끝난 세션의 최종 값. 서버가 5초 동안 함께 보내서 짧게 끝난 앱도 모니터에 보인다. */
enum rc_session_state { RC_STATE_IDLE = 0, RC_STATE_WAIT = 1, RC_STATE_RUN = 2, RC_STATE_CLOSED = 3 };

typedef struct {
    uint32_t nsessions;    /* 뒤따르는 rc_session_stat 개수 (최근에 끝난 세션 포함) */
    uint32_t max_clients;  /* 서버가 받는 최대 세션 수 */
    uint32_t queue_len;    /* FIFO에서 GPU 차례를 기다리는 세션 수 (state == WAIT) */
    uint32_t reserved;
} rc_stats_hdr;

typedef struct {                 /* 세션 하나 = 64바이트 */
    uint64_t id;                 /* 서버가 접속 순서대로 붙이는 번호 */
    uint32_t pid;                /* HELLO로 받은 클라이언트 pid (클라이언트 컴퓨터 기준) */
    uint32_t state;              /* rc_session_state */
    uint64_t used, quota;        /* GPU 메모리 사용량과 한도 (바이트). CLOSED이면 used는 최대 사용량 */
    uint64_t nallocs, jobs;      /* cudaMalloc으로 잡고 있는 블록 수(CLOSED이면 최대값), 끝낸 GPU 작업 수 */
    uint64_t wait_ns, run_ns;    /* 누적 FIFO 대기 시간, 누적 GPU 실행 시간 */
} rc_session_stat;

/* OP_EVENTS 응답 = rc_events_hdr + rc_event[nevents].
 * 서버는 세션의 접속·종료·오류를 순번(seq, 1부터)을 붙여 원형 버퍼에 남긴다.
 * 모니터는 마지막으로 받은 seq를 since로 보내고, 그 뒤의 이벤트만 받는다(처음에는 0). */
enum rc_event_kind {
    RC_EVENT_CONNECT = 1,  /* HELLO를 받음.     pid                                  */
    RC_EVENT_CLOSE = 2,    /* 세션이 끝남.      a = jobs, b = wait_ns, c = run_ns, d = 최대 GPU 메모리 */
    RC_EVENT_ERROR = 3,    /* 요청이 실패함.    op, status, a = 요청 크기(cudaMalloc은 할당 크기) */
};

typedef struct {
    uint32_t nevents;      /* 뒤따르는 rc_event 개수 */
    uint32_t lost;         /* since 뒤의 이벤트 중 버퍼가 넘쳐 덮어써진 개수 */
    uint64_t last_seq;     /* 서버에 있는 가장 새 이벤트의 seq (없으면 0) */
} rc_events_hdr;

typedef struct {                 /* 이벤트 하나 = 72바이트 */
    uint64_t seq;
    uint64_t time_ns;            /* CLOCK_REALTIME, 1970년 기준 ns */
    uint64_t session;            /* 세션 id */
    uint32_t kind;               /* rc_event_kind */
    uint32_t pid;
    uint32_t op;                 /* RC_EVENT_ERROR: 실패한 요청의 OP_* */
    int32_t  status;             /* RC_EVENT_ERROR: 응답 상태 */
    uint64_t a, b, c, d;         /* 종류별 값 (위 enum 설명) */
} rc_event;

_Static_assert(sizeof(rc_events_hdr) == 16, "rc_events_hdr must stay 16 bytes");
_Static_assert(sizeof(rc_event) == 72, "rc_event must stay 72 bytes");
_Static_assert(sizeof(rc_stats_hdr) == 16, "rc_stats_hdr must stay 16 bytes");
_Static_assert(sizeof(rc_session_stat) == 64, "rc_session_stat must stay 64 bytes");

#define RC_MONITOR_DETAIL_MAX 16
typedef struct {
    uint64_t id, requests;
} rc_session_requests;
typedef struct {
    uint32_t nsessions, nqueued;
    rc_session_requests sessions[RC_MONITOR_DETAIL_MAX];
    uint64_t queue[RC_MONITOR_DETAIL_MAX];
} rc_monitor_detail;
_Static_assert(sizeof(rc_monitor_detail) == 392, "rc_monitor_detail must stay 392 bytes");

#endif
