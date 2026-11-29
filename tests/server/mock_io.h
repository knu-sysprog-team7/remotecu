#ifndef RC_MOCK_IO_H
#define RC_MOCK_IO_H

#include <stddef.h>

void rc_mock_io_reset(int fd);
void rc_mock_io_input(int fd, const void *data, size_t size);
void rc_mock_io_fail_send(int fd, int zero_progress);
size_t rc_mock_io_output(int fd, void *data, size_t capacity);

#endif
