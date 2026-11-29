#ifndef RC_GPU_H
#define RC_GPU_H

#include <stddef.h>
#include <stdint.h>
#include "resource.h"

/* CUDA Runtime status values on the wire; no Toolkit dependency outside gpu.c. */
enum {
    RC_SUCCESS = 0, RC_INVALID_VALUE = 1, RC_OUT_OF_MEMORY = 2,
    RC_INITIALIZATION_ERROR = 3, RC_INVALID_FUNCTION = 98, RC_UNKNOWN = 999
};
typedef struct { void *context, *stream; } rc_gpu;

int rc_gpu_init(void);
int rc_gpu_open(rc_gpu *g);
int rc_gpu_sync(rc_gpu *g);
void rc_gpu_close(rc_gpu *g, rc_resources *r);
int rc_gpu_malloc(uint64_t size, uint64_t *ptr);
int rc_gpu_free(uint64_t ptr);
int rc_gpu_h2d(uint64_t dst, const void *src, size_t n);
int rc_gpu_d2h(void *dst, uint64_t src, size_t n);
int rc_gpu_d2d(rc_gpu *g, uint64_t dst, uint64_t src, size_t n);
int rc_gpu_memset(rc_gpu *g, uint64_t ptr, unsigned char value, size_t n);
int rc_gpu_module(const void *image, void **module);
int rc_gpu_function(void *module, const char *name, rc_function *out);
int rc_gpu_launch(rc_gpu *g, const rc_function *f, const rc_launch_hdr *h, void **params);

#endif
