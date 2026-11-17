#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <sys/types.h>
#include "mock_io.h"

/* Deterministic fragmented transport, EINTR, EOF, and send failure injection. */
static struct {
    unsigned char input[65536], output[65536];
    size_t nin, read, nout;
    int interrupted_send, interrupted_recv, fail;
} wires[8];
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;

void rc_mock_io_reset(int fd)
{
    assert(fd >= 0 && fd < 8);
    pthread_mutex_lock(&mutex); memset(&wires[fd], 0, sizeof wires[fd]); pthread_mutex_unlock(&mutex);
}

void rc_mock_io_input(int fd, const void *data, size_t n)
{
    pthread_mutex_lock(&mutex);
    assert(n <= sizeof wires[fd].input - wires[fd].nin);
    memcpy(wires[fd].input + wires[fd].nin, data, n); wires[fd].nin += n;
    pthread_mutex_unlock(&mutex);
}

void rc_mock_io_fail_send(int fd, int zero_progress)
{
    pthread_mutex_lock(&mutex); wires[fd].fail = zero_progress ? 1 : 2; pthread_mutex_unlock(&mutex);
}

size_t rc_mock_io_output(int fd, void *data, size_t capacity)
{
    pthread_mutex_lock(&mutex);
    size_t n = wires[fd].nout;
    assert(n <= capacity);
    if (n) memcpy(data, wires[fd].output, n);
    pthread_mutex_unlock(&mutex);
    return n;
}

ssize_t rc_test_send(int fd, const void *data, size_t n, int flags)
{
    (void)flags;
    pthread_mutex_lock(&mutex);
    if (!wires[fd].interrupted_send++) { pthread_mutex_unlock(&mutex); errno = EINTR; return -1; }
    if (wires[fd].fail) {
        int fail = wires[fd].fail;
        pthread_mutex_unlock(&mutex); errno = EPIPE;
        return fail == 1 ? 0 : -1;
    }
    if (n > 5) n = 5;
    assert(n <= sizeof wires[fd].output - wires[fd].nout);
    memcpy(wires[fd].output + wires[fd].nout, data, n); wires[fd].nout += n;
    pthread_mutex_unlock(&mutex);
    return (ssize_t)n;
}

ssize_t rc_test_recv(int fd, void *data, size_t n, int flags)
{
    (void)flags;
    pthread_mutex_lock(&mutex);
    if (!wires[fd].interrupted_recv++) { pthread_mutex_unlock(&mutex); errno = EINTR; return -1; }
    size_t available = wires[fd].nin - wires[fd].read;
    if (n > available) n = available;
    if (n > 3) n = 3;
    memcpy(data, wires[fd].input + wires[fd].read, n); wires[fd].read += n;
    pthread_mutex_unlock(&mutex);
    return (ssize_t)n;
}
