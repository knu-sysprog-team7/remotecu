#ifndef RC_IO_H
#define RC_IO_H

#include <errno.h>
#include <stddef.h>
#include <sys/types.h>
#include <sys/socket.h>

static inline int rc_send_all(int fd, const void *buf, size_t n)
{
    const char *p = (const char *)buf;
    while (n) {
        size_t chunk = n > 0x40000000U ? 0x40000000U : n;
        ssize_t k = send(fd, p, chunk, MSG_NOSIGNAL);
        if (k < 0) { if (errno == EINTR) continue; return -1; }
        if (!k) { errno = EPIPE; return -1; }
        p += k;
        n -= (size_t)k;
    }
    return 0;
}

static inline int rc_recv_all(int fd, void *buf, size_t n)
{
    char *p = (char *)buf;
    while (n) {
        size_t chunk = n > 0x40000000U ? 0x40000000U : n;
        ssize_t k = recv(fd, p, chunk, 0);
        if (k < 0) { if (errno == EINTR) continue; return -1; }
        if (!k) { errno = ECONNRESET; return -1; }
        p += k;
        n -= (size_t)k;
    }
    return 0;
}

#endif
