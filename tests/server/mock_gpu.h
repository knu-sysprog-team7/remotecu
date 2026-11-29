#ifndef RC_MOCK_GPU_H
#define RC_MOCK_GPU_H

#include <stddef.h>

/* CPU-only test controls. No test backend is linked into rcuda-server. */
void rc_mock_hold_completion(int hold);
void rc_mock_wait_launch(void);
void rc_mock_fail_sync(void);
size_t rc_mock_live_allocations(void);
size_t rc_mock_live_contexts(void);
size_t rc_mock_live_modules(void);

#endif
