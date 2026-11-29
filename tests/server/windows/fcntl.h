#pragma once
#include_next <fcntl.h>
#define F_SETFD 1
#define FD_CLOEXEC 1
#define F_SETFL 2
#define O_NONBLOCK 2048
int fcntl(int, int, ...);
