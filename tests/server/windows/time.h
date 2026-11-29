#pragma once
#include_next <time.h>
#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 1
#endif
int clock_gettime(int, struct timespec *);
int nanosleep(const struct timespec *, struct timespec *);
