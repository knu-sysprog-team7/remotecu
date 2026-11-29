#include <stdio.h>
#include <string.h>
#include <cuda.h>
#include <cuda_runtime_api.h>
#include "gpu.h"

/* Never collapse every Driver failure into cudaErrorUnknown. Keep the original log. */
static int driver_status(const char *operation, CUresult result)
{
    if (result == CUDA_SUCCESS) return RC_SUCCESS;
    const char *name = NULL, *message = NULL;
    cuGetErrorName(result, &name);
    cuGetErrorString(result, &message);
    fprintf(stderr, "[gpu] %s: %d %s: %s\n", operation, (int)result,
            name ? name : "unknown", message ? message : "no description");
    switch (result) {
    case CUDA_ERROR_INVALID_VALUE: return cudaErrorInvalidValue;
    case CUDA_ERROR_OUT_OF_MEMORY: return cudaErrorMemoryAllocation;
    case CUDA_ERROR_NOT_INITIALIZED:
    case CUDA_ERROR_DEINITIALIZED:
    case CUDA_ERROR_INVALID_CONTEXT: return cudaErrorInitializationError;
    case CUDA_ERROR_NO_DEVICE: return cudaErrorNoDevice;
    case CUDA_ERROR_INVALID_DEVICE: return cudaErrorInvalidDevice;
    case CUDA_ERROR_INVALID_IMAGE: return cudaErrorInvalidKernelImage;
    case CUDA_ERROR_NO_BINARY_FOR_GPU: return cudaErrorNoKernelImageForDevice;
    case CUDA_ERROR_INVALID_PTX: return cudaErrorInvalidPtx;
    case CUDA_ERROR_UNSUPPORTED_PTX_VERSION: return cudaErrorUnsupportedPtxVersion;
    case CUDA_ERROR_NOT_FOUND: return cudaErrorInvalidDeviceFunction;
    case CUDA_ERROR_INVALID_HANDLE: return cudaErrorInvalidResourceHandle;
    case CUDA_ERROR_LAUNCH_OUT_OF_RESOURCES: return cudaErrorLaunchOutOfResources;
    case CUDA_ERROR_LAUNCH_FAILED: return cudaErrorLaunchFailure;
    case CUDA_ERROR_ILLEGAL_ADDRESS: return cudaErrorIllegalAddress;
    case CUDA_ERROR_LAUNCH_TIMEOUT: return cudaErrorLaunchTimeout;
    case CUDA_ERROR_NOT_SUPPORTED: return cudaErrorNotSupported;
    default: return cudaErrorUnknown;
    }
}

#define DRIVER(call) driver_status(#call, (call))

int rc_gpu_init(void)
{
    int status = DRIVER(cuInit(0));
    if (status) return status;
    CUdevice device;
    status = DRIVER(cuDeviceGet(&device, 0));
    if (status) return status;
    char name[256] = {0};
    int version = 0;
    status = DRIVER(cuDeviceGetName(name, sizeof name, device));
    if (status) return status;
    status = DRIVER(cuDriverGetVersion(&version));
    if (status) return status;
    fprintf(stderr, "[gpu] device 0: %s, driver CUDA API %d\n", name, version);
    return RC_SUCCESS;
}

int rc_gpu_open(rc_gpu *g)
{
    CUdevice device;
    CUcontext context = NULL;
    CUstream stream = NULL;
    memset(g, 0, sizeof *g);
    int status = DRIVER(cuDeviceGet(&device, 0));
    if (status) return status;
#if CUDA_VERSION >= 13000
    status = DRIVER(cuCtxCreate(&context, NULL, CU_CTX_SCHED_BLOCKING_SYNC, device));
#else
    status = DRIVER(cuCtxCreate(&context, CU_CTX_SCHED_BLOCKING_SYNC, device));
#endif
    if (status) return status;
    status = DRIVER(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING));
    if (status) { DRIVER(cuCtxDestroy(context)); return status; }
    g->context = context;
    g->stream = stream;
    return RC_SUCCESS;
}

/* Wait for all work in this session's context, not only its stream.
 * Kernels, memset and D2D run on the session stream (CU_STREAM_NON_BLOCKING), but
 * H2D/D2H use blocking cuMemcpy on the context's NULL stream. A non-blocking stream
 * does not wait for the NULL stream, and a pageable H2D copy may return before its
 * DMA finishes. Waiting on the stream alone let the next kernel race that DMA
 * (tests/client_threads.cu failed). The context belongs to one session only. */
int rc_gpu_sync(rc_gpu *g)
{
    (void)g;
    return DRIVER(cuCtxSynchronize());
}

void rc_gpu_close(rc_gpu *g, rc_resources *resources)
{
    uint64_t quota = resources->quota;
    if (g->context) {
        /* Only this worker uses the context. Destruction is a fallback for failed frees. */
        if (!DRIVER(cuCtxSetCurrent((CUcontext)g->context))) {
            rc_gpu_sync(g);
            for (size_t i = 0; i < resources->nallocs; ++i)
                rc_gpu_free(resources->allocations[i].base);
            for (uint32_t i = 0; i < resources->nmodules; ++i)
                DRIVER(cuModuleUnload((CUmodule)resources->modules[i]));
            if (g->stream) DRIVER(cuStreamDestroy((CUstream)g->stream));
        }
        DRIVER(cuCtxDestroy((CUcontext)g->context));
    }
    memset(g, 0, sizeof *g);
    rc_resources_init(resources, quota);
}

int rc_gpu_malloc(uint64_t size, uint64_t *ptr)
{
    CUdeviceptr device_ptr = 0;
    int status = DRIVER(cuMemAlloc(&device_ptr, (size_t)size));
    *ptr = (uint64_t)device_ptr;
    return status;
}

int rc_gpu_free(uint64_t ptr) { return DRIVER(cuMemFree((CUdeviceptr)ptr)); }

/* Blocking host copies accept pageable request/response buffers. They run on this
 * session's context NULL stream; rc_gpu_sync() waits for them before the next job. */
int rc_gpu_h2d(uint64_t dst, const void *src, size_t n)
{
    return n ? DRIVER(cuMemcpyHtoD((CUdeviceptr)dst, src, n)) : RC_SUCCESS;
}

int rc_gpu_d2h(void *dst, uint64_t src, size_t n)
{
    return n ? DRIVER(cuMemcpyDtoH(dst, (CUdeviceptr)src, n)) : RC_SUCCESS;
}

int rc_gpu_d2d(rc_gpu *g, uint64_t dst, uint64_t src, size_t n)
{
    return n ? DRIVER(cuMemcpyDtoDAsync((CUdeviceptr)dst, (CUdeviceptr)src,
                                      n, (CUstream)g->stream)) : RC_SUCCESS;
}

int rc_gpu_memset(rc_gpu *g, uint64_t ptr, unsigned char value, size_t n)
{
    return n ? DRIVER(cuMemsetD8Async((CUdeviceptr)ptr, value, n,
                                    (CUstream)g->stream)) : RC_SUCCESS;
}

int rc_gpu_module(const void *image, void **module)
{
    CUmodule m = NULL;
    int status = DRIVER(cuModuleLoadData(&m, image));
    if (!status) *module = m;
    return status;
}

int rc_gpu_function(void *module, const char *name, rc_function *out)
{
    rc_function f = {0};
    CUfunction function = NULL;
    int status = DRIVER(cuModuleGetFunction(&function, (CUmodule)module, name));
    if (status) return status;
    f.handle = function;
    for (size_t i = 0; i <= RC_MAX_PARAMS; ++i) {
        size_t offset = 0, size = 0;
        CUresult result = cuFuncGetParamInfo(function, i, &offset, &size);
        /* INVALID_VALUE marks the end. Other errors are not parameter counts. */
        if (result == CUDA_ERROR_INVALID_VALUE) break;
        if (result != CUDA_SUCCESS) return driver_status("cuFuncGetParamInfo", result);
        if (i == RC_MAX_PARAMS || size > SIZE_MAX - offset) return RC_INVALID_VALUE;
        f.sizes[f.nparams++] = size;
    }
    size_t packed, scratch;
    if (rc_argument_layout(&f, &packed, &scratch)) return RC_INVALID_VALUE;
    *out = f;
    return RC_SUCCESS;
}

int rc_gpu_launch(rc_gpu *g, const rc_function *f, const rc_launch_hdr *h, void **params)
{
    return DRIVER(cuLaunchKernel((CUfunction)f->handle,
        h->grid[0], h->grid[1], h->grid[2], h->block[0], h->block[1], h->block[2],
        h->shmem, (CUstream)g->stream, params, NULL));
}
