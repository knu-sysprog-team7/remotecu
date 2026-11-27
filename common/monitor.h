/* monitor.h — 클라이언트 라이브러리가 모니터(rcuda-top client)로 보내는 호출 기록
 *
 * 앱을 RCUDA_MONITOR=<소켓 경로> 로 실행하면, libremotecuda.so가 서버 요청을 하나 끝낼 때마다
 * 기록 하나를 그 경로의 UNIX 도메인 datagram 소켓으로 보낸다. datagram 하나 = 기록 하나다.
 * 서버는 이 기록을 쓰지 않는다. 클라이언트 라이브러리와 모니터만 공유한다.
 */
#ifndef RC_MONITOR_H
#define RC_MONITOR_H

#include <stdint.h>
#include "../protocol.h"

#define RC_CALL_TYPES (OP_SYNC + 1)
#define RC_RECENT_CALLS 32

#define RC_MONITOR_ENV          "RCUDA_MONITOR"
#define RC_MONITOR_DEFAULT_PATH "/tmp/rcuda-top.sock"

typedef struct {                 /* 요청 하나 = 128바이트 */
    uint32_t pid;                /* 앱 프로세스 */
    uint32_t op;                 /* protocol.h 의 OP_* */
    int32_t  status;             /* 서버 응답 상태 (0 = 성공) */
    uint32_t func_id;            /* OP_REGISTER_FUNC, OP_LAUNCH 일 때 커널 번호 */
    uint64_t bytes;              /* 보낸 payload + 받은 응답 바이트 */
    uint64_t start_ns;           /* 요청 시각 (CLOCK_REALTIME, 1970년 기준 ns) */
    uint64_t dur_ns;             /* 요청부터 응답까지 걸린 시간 (CLOCK_MONOTONIC) */
    char     name[88];           /* OP_REGISTER_FUNC: 커널 이름, OP_LAUNCH: "<<<블록 수,블록당 스레드>>>" */
} rc_monitor_rec;

_Static_assert(sizeof(rc_monitor_rec) == 128, "rc_monitor_rec must stay 128 bytes");

#endif
