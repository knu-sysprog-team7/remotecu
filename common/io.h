/* common/io.h — 클라이언트(A)와 서버(C)가 함께 쓰는 소켓 송수신 계층 [B 담당]
 *   v1 쓰기 버퍼링  메시지 하나를 send 한 번으로
 *   v2 읽기 버퍼링  작은 메시지를 recv 한 번으로 (CS:APP RIO), 상태는 스레드마다 하나(weak)
 *   v3 MSG_WAITALL  큰 수신은 다 찬 뒤 한 번에
 *   v4 H2D 청크     큰 Host→GPU 복사를 1MB 조각 요청들로 (rCUDA 논문 3.4절)
 *   v5 D2H 청크     큰 GPU→Host 복사를 1MB 조각 요청들로
 *   v6 소켓 확인    닫힌 소켓의 남은 바이트를 같은 fd 번호의 새 연결에 넘기지 않음 (A의 모니터 스레드)
 */
#ifndef RC_IO_H
#define RC_IO_H

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include "../protocol.h"

/* 요청·응답 헤더는 모양이 같다(16B, reserved 는 4번째, len 은 8번째 바이트). 바뀌면 컴파일 오류. */
_Static_assert(sizeof(rc_req_hdr) == 16 && sizeof(rc_resp_hdr) == 16, "header must be 16 bytes");
_Static_assert(offsetof(rc_req_hdr, len) == 8 && offsetof(rc_resp_hdr, len) == 8, "len at offset 8");
_Static_assert(offsetof(rc_req_hdr, reserved) == 4 && offsetof(rc_resp_hdr, reserved) == 4, "reserved at 4");

#define RC_IO_CALL_MAX  0x40000000U   /* send/recv 한 번에 넘기는 최대 1GB */
#define RC_WBUF_SIZE    (16u << 10)   /* 쓰기 버퍼 16KB */
#define RC_RBUF_SIZE    (16u << 10)   /* 읽기 버퍼 16KB (작은/큰 수신의 기준) */
#define RC_CHUNK_SIZE   (1u << 20)    /* 청크 조각 1MB (조각 크기 실험에서 가장 빨랐던 값) */
#define RC_D2H_WINDOW   4u            /* D2H 조각 요청을 미리 보내 두는 개수 */
#ifndef MSG_WAITALL
#define MSG_WAITALL 0                 /* 플래그가 없는 환경(C의 윈도우 시험 헤더)에서는 효과 없음 */
#endif

/* ---------- [v0] 기본 송수신: 부분 전송·EINTR 을 처리하며 끝까지 ---------- */

static inline int rc__send_raw(int fd, const void *buf, size_t n)
{
    const char *p = (const char *)buf;
    while (n) {
        size_t chunk = n > RC_IO_CALL_MAX ? RC_IO_CALL_MAX : n;
        ssize_t k = send(fd, p, chunk, MSG_NOSIGNAL);
        if (k < 0) { if (errno == EINTR) continue; return -1; }
        if (!k) { errno = EPIPE; return -1; }
        p += k;
        n -= (size_t)k;
    }
    return 0;
}

static inline int rc__recv_raw(int fd, void *buf, size_t n, int flags)
{
    char *p = (char *)buf;
    while (n) {
        size_t chunk = n > RC_IO_CALL_MAX ? RC_IO_CALL_MAX : n;
        ssize_t k = recv(fd, p, chunk, flags);
        if (k < 0) { if (errno == EINTR) continue; return -1; }
        if (!k) { errno = ECONNRESET; return -1; }
        p += k;
        n -= (size_t)k;
    }
    return 0;
}

/* ---------- [v1] 두 버퍼를 sendmsg 한 번으로 (scatter-gather) ---------- */
#ifdef send
/* C의 단위 시험은 -Dsend=가짜 로 send 만 바꾼다. 그때는 send 두 번으로 대신한다. */
static inline int rc__send2(int fd, const void *a, size_t na, const void *b, size_t nb)
{
    return rc__send_raw(fd, a, na) || rc__send_raw(fd, b, nb) ? -1 : 0;
}
#else
#include <sys/uio.h>
static inline int rc__send2(int fd, const void *a, size_t na, const void *b, size_t nb)
{
    struct iovec iov[2] = { { (void *)a, na }, { (void *)b, nb } };
    struct iovec *v = iov;
    int cnt = 2;
    if (!na) { v++; cnt--; }
    while (cnt) {
        struct msghdr m;
        memset(&m, 0, sizeof m);
        m.msg_iov = v;
        m.msg_iovlen = (size_t)cnt;
        ssize_t k = sendmsg(fd, &m, MSG_NOSIGNAL);
        if (k < 0) { if (errno == EINTR) continue; return -1; }
        if (!k) { errno = EPIPE; return -1; }
        size_t done = (size_t)k;
        while (cnt && done >= v->iov_len) { done -= v->iov_len; v++; cnt--; }
        if (cnt) { v->iov_base = (char *)v->iov_base + done; v->iov_len -= done; }
    }
    return 0;
}
#endif

/* ---------- 연결 상태: 스레드마다 하나 ----------
 * A는 잠금 안에서 요청·응답을 끝내고, C는 연결마다 스레드가 하나라 잠금 없이 섞이지 않는다.
 * weak: 이 헤더를 include 한 여러 .c 파일(C의 connection.c, dispatch.c)이 같은 변수 하나를 쓰게 한다. */
typedef struct {
    int fd;               /* 담당 소켓 (-1 = 없음) */
    unsigned long ino;    /* [v6] 담당 소켓의 고유 번호 (fd 번호는 닫힌 뒤 재사용될 수 있음) */
    int is_client;        /* 처음 한 일이 보내기면 클라이언트 */
    uint64_t left;        /* [v1] 보내는 메시지에서 남은 바이트 (0 = 메시지 사이) */
    size_t wlen;          /* [v1] wbuf 에 모인 바이트 */
    size_t rpos, rlen;    /* [v2] rbuf 에서 아직 안 꺼낸 범위 */
    /* [v4] H2D 청크 */
    int splitting;
    unsigned dst_got;
    unsigned char dst_bytes[8];
    uint64_t dst, data_left, piece_left;
    uint32_t nresp;
    /* [v5] D2H 청크 */
    int d2h_cand;         /* 방금 받은 헤더가 D2H 요청이라 본문(src, count)을 기다리는 중 */
    int d2h_active;       /* 조각 요청을 보냈고 아직 A에게 다 넘기지 않음 */
    int d2h_ready;        /* 조각을 다 모았고 A가 본문을 가져가길 기다림 */
    int32_t d2h_status;   /* 조각 응답 중 첫 번째 오류 */
    uint64_t d2h_src, d2h_total, d2h_sent, d2h_got, d2h_pos;
    uint32_t d2h_inflight;
    char *d2h_buf;        /* 조각을 모으는 임시 메모리 */
    char wbuf[RC_WBUF_SIZE];
    char rbuf[RC_RBUF_SIZE];
} rc_io_state;

__attribute__((weak)) _Thread_local rc_io_state rc__io = { .fd = -1 };

/* 오류가 난 연결의 상태를 모두 버린다(남은 바이트가 다음 연결로 새지 않게). */
static inline void rc__io_reset(rc_io_state *s)
{
    s->fd = -1;
    s->left = 0;
    s->wlen = 0;
    s->rpos = s->rlen = 0;
    s->splitting = 0;
    s->nresp = 0;
    s->d2h_cand = s->d2h_active = s->d2h_ready = 0;
    free(s->d2h_buf);
    s->d2h_buf = NULL;
}

/* fd 의 상태를 꺼낸다. 다른 소켓의 일이 남아 있으면 NULL(호출한 쪽은 v0 방식으로). */
static inline rc_io_state *rc__io_get(int fd, int sending)
{
    rc_io_state *s = &rc__io;
    if (s->fd == fd) return s;
    if (s->left || s->wlen || s->rpos < s->rlen || s->nresp || s->d2h_active) return NULL;
    struct stat st;
    s->fd = fd;
    s->is_client = sending;
    s->ino = fstat(fd, &st) == 0 ? (unsigned long)st.st_ino : 0;   /* [v6] 이 소켓의 고유 번호 */
    return s;
}

/* [v6] 미리 받아 둔 바이트가 아직 이 소켓의 것인지 확인한다.
 * 한 스레드가 여러 연결을 돌아가며 처리하다(A의 서버 모니터) 연결을 닫으면, 새 연결이 같은 fd 번호를 받을 수 있다.
 * 16B 읽기에 남은 바이트가 있을 때만 fstat 으로 확인한다. 작은 요청은 늘지 않고, 본문이 16B인 D2H 요청에서 서버가 1번 더 부른다. */
static inline void rc__check_socket(rc_io_state *s, int fd)
{
    struct stat st;
    if (fstat(fd, &st) != 0 || (unsigned long)st.st_ino == s->ino) return;
    rc__io_reset(s);                                   /* 다른 소켓: 남은 것을 모두 버린다 */
    s->fd = fd;
    s->is_client = 0;
    s->ino = (unsigned long)st.st_ino;
}

static inline int rc__flush(rc_io_state *s)
{
    if (!s->wlen) return 0;
    int r = rc__send_raw(s->fd, s->wbuf, s->wlen);
    s->wlen = 0;
    if (r) rc__io_reset(s);
    return r;
}

static inline int rc__send_plain(rc_io_state *s, int fd, const void *buf, size_t n)
{
    int r = rc__send_raw(fd, buf, n);
    if (r && s) rc__io_reset(s);
    return r;
}

/* ---------- [v4] 큰 H2D 를 조각 요청들로 ----------
 * 원래 [헤더 len=8+N][dst][데이터 N] → [헤더 len=8+C][dst][C바이트], [헤더][dst+C][C바이트] …
 * 조각마다 응답을 기다리지 않고 보내고, 응답은 rc_recv_all 에서 하나로 합친다. */
static inline int rc__split_send(rc_io_state *s, int fd, const void *buf, size_t n)
{
    const char *p = (const char *)buf;
    while (n) {
        if (s->dst_got < 8) {
            size_t k = 8 - s->dst_got < n ? 8 - s->dst_got : n;
            memcpy(s->dst_bytes + s->dst_got, p, k);
            s->dst_got += (unsigned)k;
            p += k;
            n -= k;
            if (s->dst_got == 8) memcpy(&s->dst, s->dst_bytes, 8);
            continue;
        }
        if (s->piece_left == 0) {
            uint64_t k = s->data_left < RC_CHUNK_SIZE ? s->data_left : RC_CHUNK_SIZE;
            rc_req_hdr h = { OP_MEMCPY_H2D, 0, 8 + k };
            memcpy(s->wbuf, &h, sizeof h);
            memcpy(s->wbuf + sizeof h, &s->dst, 8);
            s->wlen = sizeof h + 8;
            s->dst += k;
            s->piece_left = k;
            s->nresp++;
        }
        size_t m = s->piece_left < n ? (size_t)s->piece_left : n;
        if (rc__send2(fd, s->wbuf, s->wlen, p, m)) { rc__io_reset(s); return -1; }
        s->wlen = 0;
        s->piece_left -= m;
        s->data_left -= m;
        p += m;
        n -= m;
    }
    return 0;
}

/* ---------- [v5] 큰 D2H 를 조각 요청들로 ----------
 * 원래 [헤더 len=16][src][count] → [헤더][src][C], [헤더][src+C][C] … 를 최대 4개씩 미리 보낸다.
 * 조각 데이터는 임시 메모리에 모으고, 모든 조각이 성공했는지 확인한 뒤에 A에게 응답 하나로 넘긴다.
 * (A는 응답 헤더를 먼저 읽기 때문에, 다 확인하기 전에 "성공"을 말하면 중간 오류를 알릴 수 없다) */
static inline int rc__d2h_request_more(rc_io_state *s)
{
    while (s->d2h_inflight < RC_D2H_WINDOW && s->d2h_sent < s->d2h_total && !s->d2h_status) {
        uint64_t k = s->d2h_total - s->d2h_sent < RC_CHUNK_SIZE ? s->d2h_total - s->d2h_sent : RC_CHUNK_SIZE;
        rc_req_hdr h = { OP_MEMCPY_D2H, 0, 16 };
        uint64_t body[2] = { s->d2h_src + s->d2h_sent, k };
        memcpy(s->wbuf + s->wlen, &h, sizeof h);
        memcpy(s->wbuf + s->wlen + sizeof h, body, sizeof body);
        s->wlen += sizeof h + sizeof body;
        s->d2h_sent += k;
        s->d2h_inflight++;
    }
    return rc__flush(s);
}

/* 원래 D2H 요청 하나(헤더+본문 32B)가 wbuf 에 다 모였을 때: 크면 조각 요청으로 바꾸고, 아니면 그대로 보낸다. */
static inline int rc__d2h_start_or_flush(rc_io_state *s)
{
    uint64_t body[2];
    memcpy(body, s->wbuf + sizeof(rc_req_hdr), sizeof body);
    s->d2h_cand = 0;
    if (body[1] <= RC_CHUNK_SIZE || body[1] != (uint64_t)(size_t)body[1]) return rc__flush(s);
    char *buf = (char *)malloc((size_t)body[1]);
    if (!buf) return rc__flush(s);                    /* 임시 메모리가 없으면 나누지 않고 보낸다 */
    s->wlen = 0;                                      /* 원래 요청은 보내지 않는다 */
    s->d2h_active = 1;
    s->d2h_ready = 0;
    s->d2h_status = 0;
    s->d2h_src = body[0];
    s->d2h_total = body[1];
    s->d2h_sent = s->d2h_got = s->d2h_pos = 0;
    s->d2h_inflight = 0;
    s->d2h_buf = buf;
    return rc__d2h_request_more(s);
}

/* ---------- rc_send_all: [v1] 모아서 한 번에 + [v4] H2D 나누기 + [v5] D2H 판단 ---------- */
static inline int rc_send_all(int fd, const void *buf, size_t n)
{
    if (!n) return 0;
    rc_io_state *s = rc__io_get(fd, 1);
    if (!s) return rc__send_raw(fd, buf, n);

    if (s->left == 0) {                               /* 새 메시지의 시작 */
        rc_req_hdr h;
        if (n != sizeof h) return rc__send_plain(s, fd, buf, n);
        memcpy(&h, buf, sizeof h);
        if (h.reserved || h.len == 0 || h.len > SIZE_MAX - n)
            return rc__send_plain(s, fd, buf, n);    /* 규약 밖 데이터, 헤더뿐인 메시지는 그대로 */
        if (s->nresp || s->d2h_active) {             /* 앞 요청의 응답을 안 읽고 새 요청 → 규약 위반 */
            errno = EPROTO;
            rc__io_reset(s);
            return -1;
        }
        s->left = n + h.len;
        if (s->is_client && h.op == OP_MEMCPY_H2D && h.len >= 8 && h.len - 8 > RC_CHUNK_SIZE) {
            s->splitting = 1;                         /* [v4] 나눠 보내기 시작, 원래 헤더는 안 보냄 */
            s->dst_got = 0;
            s->data_left = h.len - 8;
            s->piece_left = 0;
            s->left -= n;
            return 0;
        }
        s->d2h_cand = s->is_client && h.op == OP_MEMCPY_D2H && h.len == 16;   /* [v5] 본문을 보고 판단 */
    }
    if (n > s->left) {                                /* 헤더가 약속한 것보다 많음(규약 위반) → 그대로 */
        if (rc__flush(s)) return -1;
        s->left = 0;
        s->splitting = 0;
        s->d2h_cand = 0;
        return rc__send_plain(s, fd, buf, n);
    }
    s->left -= n;

    if (s->splitting) {
        int r = rc__split_send(s, fd, buf, n);
        if (!s->left) s->splitting = 0;
        return r;
    }
    if (s->wlen + n <= RC_WBUF_SIZE) {                /* 작은 조각: 모은다 */
        memcpy(s->wbuf + s->wlen, buf, n);
        s->wlen += n;
        if (s->left) return 0;
        return s->d2h_cand ? rc__d2h_start_or_flush(s) : rc__flush(s);   /* 메시지 끝 */
    }
    int r = rc__send2(fd, s->wbuf, s->wlen, buf, n);  /* 큰 조각: 모은 것과 함께 한 번에 */
    s->wlen = 0;
    if (r) rc__io_reset(s);
    return r;
}

/* ---------- [v2][v3] 버퍼를 거치는 수신 (CS:APP rio_readnb 구조) ----------
 * ① 미리 받아 둔 바이트부터 ② 16KB 이상 남으면 사용자 버퍼로 바로, MSG_WAITALL
 * ③ 작으면 recv 한 번으로 와 있는 만큼(최대 16KB) 받아 두고 필요한 만큼 꺼낸다. */
static inline int rc__recv_buffered(rc_io_state *s, int fd, void *buf, size_t n)
{
    char *p = (char *)buf;
    if (s->rpos < s->rlen) {
        size_t k = s->rlen - s->rpos < n ? s->rlen - s->rpos : n;
        memcpy(p, s->rbuf + s->rpos, k);
        s->rpos += k;
        p += k;
        n -= k;
        if (!n) return 0;
    }
    if (n >= RC_RBUF_SIZE) {
        if (rc__recv_raw(fd, p, n, MSG_WAITALL)) { rc__io_reset(s); return -1; }
        return 0;
    }
    while (n) {
        ssize_t k = recv(fd, s->rbuf, RC_RBUF_SIZE, 0);
        if (k < 0) { if (errno == EINTR) continue; rc__io_reset(s); return -1; }
        if (!k) { errno = ECONNRESET; rc__io_reset(s); return -1; }
        size_t take = (size_t)k < n ? (size_t)k : n;
        memcpy(p, s->rbuf, take);
        s->rpos = take;
        s->rlen = (size_t)k;
        p += take;
        n -= take;
    }
    return 0;
}

/* [v5] 조각 응답을 모두 받는다: 성공 조각은 임시 메모리에 모으고, 오류면 첫 오류만 기억한다. */
static inline int rc__d2h_collect(rc_io_state *s, int fd)
{
    while (s->d2h_inflight) {
        rc_resp_hdr r;
        uint64_t want = s->d2h_total - s->d2h_got < RC_CHUNK_SIZE ? s->d2h_total - s->d2h_got : RC_CHUNK_SIZE;
        if (rc__recv_buffered(s, fd, &r, sizeof r)) return -1;
        s->d2h_inflight--;
        if (r.reserved || (r.status == 0 && r.len != want) || (r.status != 0 && r.len != 0)) {
            errno = EPROTO;
            rc__io_reset(s);
            return -1;
        }
        if (r.status != 0) {
            if (!s->d2h_status) s->d2h_status = r.status;   /* 첫 오류를 남기고 더 보내지 않는다 */
            s->d2h_got += want;
            continue;
        }
        if (rc__d2h_request_more(s)) return -1;            /* 다음 조각을 미리 요청(전송과 복사가 겹침) */
        if (rc__recv_buffered(s, fd, s->d2h_buf + s->d2h_got, (size_t)want)) return -1;
        s->d2h_got += want;
    }
    return 0;
}

/* ---------- rc_recv_all: 받기 전에 보내기 + [v4][v5] 조각 응답 합치기 + 버퍼 수신 ---------- */
static inline int rc_recv_all(int fd, void *buf, size_t n)
{
    if (!n) return 0;
    rc_io_state *s = rc__io_get(fd, 0);
    if (!s) return rc__recv_raw(fd, buf, n, 0);
    if (rc__flush(s)) return -1;                      /* 안 보낸 게 있으면 먼저 보낸다(교착 방지) */

    if (s->nresp) {                                   /* [v4] H2D 조각 응답 N개 → 응답 1개 */
        rc_resp_hdr out = { 0, 0, 0 };
        if (n != sizeof out) { errno = EPROTO; rc__io_reset(s); return -1; }
        while (s->nresp) {
            rc_resp_hdr r;
            if (rc__recv_buffered(s, fd, &r, sizeof r)) return -1;
            s->nresp--;
            if (r.reserved || r.len) { errno = EPROTO; rc__io_reset(s); return -1; }
            if (out.status == 0) out.status = r.status;
        }
        memcpy(buf, &out, sizeof out);
        return 0;
    }
    if (s->d2h_active && !s->d2h_ready) {             /* [v5] A가 응답 헤더를 읽을 때 조각을 모두 모은다 */
        rc_resp_hdr out = { 0, 0, 0 };
        if (n != sizeof out) { errno = EPROTO; rc__io_reset(s); return -1; }
        if (rc__d2h_collect(s, fd)) return -1;
        if (s->d2h_status) {                          /* 오류: 본문 없는 오류 응답 하나 */
            out.status = s->d2h_status;
            s->d2h_active = 0;
            free(s->d2h_buf);
            s->d2h_buf = NULL;
        } else {                                      /* 성공: 본문 = 모은 데이터 전체 */
            out.len = s->d2h_total;
            s->d2h_ready = 1;
        }
        memcpy(buf, &out, sizeof out);
        return 0;
    }
    if (s->d2h_ready) {                               /* [v5] A가 본문을 읽을 때 모은 데이터를 넘긴다 */
        if (n > s->d2h_total - s->d2h_pos) { errno = EPROTO; rc__io_reset(s); return -1; }
        memcpy(buf, s->d2h_buf + s->d2h_pos, n);
        s->d2h_pos += n;
        if (s->d2h_pos == s->d2h_total) {
            s->d2h_active = s->d2h_ready = 0;
            free(s->d2h_buf);
            s->d2h_buf = NULL;
        }
        return 0;
    }
    if (n == sizeof(rc_req_hdr) && s->rpos < s->rlen) rc__check_socket(s, fd);   /* [v6] */
    return rc__recv_buffered(s, fd, buf, n);
}

#endif /* RC_IO_H */
