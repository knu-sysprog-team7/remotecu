#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include "../common/io.h"
#include "../common/monitor_format.h"
#include "dispatch.h"
#include "local_monitor.h"

static uint64_t u64_at(const void *payload, size_t offset)
{
    uint64_t value;
    memcpy(&value, (const char *)payload + offset, sizeof value);
    return value;
}

int rc_validate_header(const rc_req_hdr *h)
{
    if (h->reserved || h->len > RC_MAX_PAYLOAD || h->len > SIZE_MAX) return RC_INVALID_VALUE;
    switch (h->op) {
    case OP_HELLO: return h->len == 4 ? RC_SUCCESS : RC_INVALID_VALUE;
    case OP_REGISTER_FATBIN: return h->len >= 16 ? RC_SUCCESS : RC_INVALID_VALUE;
    case OP_REGISTER_FUNC:
        return h->len >= 10 && h->len <= 8 + RC_MAX_NAME ? RC_SUCCESS : RC_INVALID_VALUE;
    case OP_MALLOC:
    case OP_FREE: return h->len == 8 ? RC_SUCCESS : RC_INVALID_VALUE;
    case OP_MEMCPY_H2D: return h->len >= 8 ? RC_SUCCESS : RC_INVALID_VALUE;
    case OP_LAUNCH:
        return h->len >= sizeof(rc_launch_hdr) &&
            h->len - sizeof(rc_launch_hdr) <= RC_MAX_ARG_BYTES ? RC_SUCCESS : RC_INVALID_VALUE;
    case OP_MEMCPY_D2H: return h->len == 16 ? RC_SUCCESS : RC_INVALID_VALUE;
    case OP_MEMCPY_D2D:
    case OP_MEMSET: return h->len == 24 ? RC_SUCCESS : RC_INVALID_VALUE;
    case OP_SYNC:
    case OP_BYE: return !h->len ? RC_SUCCESS : RC_INVALID_VALUE;
    default: return RC_INVALID_VALUE;
    }
}

static int in_range(const rc_resources *r, uint64_t ptr, uint64_t size)
{
    return (!ptr && !size) || rc_resource_contains(r, ptr, size);
}

int rc_validate_request(const rc_session *s, const rc_req_hdr *h, const void *p)
{
    int status = rc_validate_header(h);
    if (status || (h->len && !p)) return RC_INVALID_VALUE;
    if (h->op == OP_BYE) return RC_SUCCESS;
    if (h->op == OP_HELLO) return s->greeted ? RC_INVALID_VALUE : RC_SUCCESS;
    if (!s->greeted || s->failed) return RC_INVALID_VALUE;
    const rc_resources *r = &s->resources;
    switch (h->op) {
    case OP_REGISTER_FATBIN: {
        uint32_t magic;
        uint16_t version, header_size;
        memcpy(&magic, p, 4);
        memcpy(&version, (const char *)p + 4, 2);
        memcpy(&header_size, (const char *)p + 6, 2);
        uint64_t fat_size = u64_at(p, 8);
        if (magic != 0xba55ed50U || version != 1 || header_size < 16 ||
            header_size > h->len || !fat_size || fat_size != h->len - header_size)
            return RC_INVALID_VALUE;
        return r->nmodules < RC_MAX_MODULES ? RC_SUCCESS : RC_OUT_OF_MEMORY;
    }
    case OP_REGISTER_FUNC: {
        uint32_t ids[2];
        memcpy(ids, p, sizeof ids);
        const char *name = (const char *)p + 8;
        size_t len = (size_t)h->len - 8;
        if (ids[0] >= r->nmodules || !r->modules[ids[0]] || ids[1] >= RC_MAX_FUNCS ||
            r->functions[ids[1]].handle || !name[0] || memchr(name, 0, len) != name + len - 1)
            return RC_INVALID_VALUE;
        return RC_SUCCESS;
    }
    case OP_MALLOC: {
        uint64_t n = u64_at(p, 0);
        return !n || rc_resource_can_allocate(r, n) ? RC_SUCCESS : RC_OUT_OF_MEMORY;
    }
    case OP_FREE: {
        uint64_t ptr = u64_at(p, 0);
        return !ptr || rc_resource_find(r, ptr) ? RC_SUCCESS : RC_INVALID_VALUE;
    }
    case OP_MEMCPY_H2D:
        return in_range(r, u64_at(p, 0), h->len - 8) ? RC_SUCCESS : RC_INVALID_VALUE;
    case OP_MEMCPY_D2H: {
        uint64_t n = u64_at(p, 8);
        if (n > RC_MAX_RESPONSE || n > SIZE_MAX) return RC_INVALID_VALUE;
        return in_range(r, u64_at(p, 0), n) ? RC_SUCCESS : RC_INVALID_VALUE;
    }
    case OP_MEMCPY_D2D:
        return in_range(r, u64_at(p, 0), u64_at(p, 16)) &&
               in_range(r, u64_at(p, 8), u64_at(p, 16)) ? RC_SUCCESS : RC_INVALID_VALUE;
    case OP_MEMSET:
        if (u64_at(p, 16) > UINT32_MAX) return RC_INVALID_VALUE;
        return in_range(r, u64_at(p, 0), u64_at(p, 8)) ? RC_SUCCESS : RC_INVALID_VALUE;
    case OP_LAUNCH: {
        rc_launch_hdr launch;
        memcpy(&launch, p, sizeof launch);
        if (launch.func_id >= RC_MAX_FUNCS || !r->functions[launch.func_id].handle)
            return RC_INVALID_FUNCTION;
        const rc_function *f = &r->functions[launch.func_id];
        size_t packed, scratch;
        if (rc_argument_layout(f, &packed, &scratch) || launch.nparams != f->nparams ||
            h->len - sizeof launch != packed) return RC_INVALID_VALUE;
        uint32_t threads = 1;
        for (int i = 0; i < 3; ++i) {
            if (!launch.grid[i] || launch.grid[i] > INT_MAX || !launch.block[i] ||
                launch.block[i] > 1024 / threads) return RC_INVALID_VALUE;
            threads *= launch.block[i];
        }
        return RC_SUCCESS;
    }
    default: return RC_SUCCESS;
    }
}

/* Size shown in the monitor's error log: the requested bytes for cudaMalloc, else the payload size. */
static uint64_t error_size(const rc_req_hdr *h, const void *p)
{
    return h->op == OP_MALLOC && h->len == 8 && p ? u64_at(p, 0) : h->len;
}

int rc_reply(int fd, int status, const void *data, size_t size)
{
    if (size > RC_MAX_RESPONSE || (size && !data)) return -1;
    rc_resp_hdr response = {status, 0, size};
    if (rc_send_all(fd, &response, sizeof response)) return -1;
    return size ? rc_send_all(fd, data, size) : 0;
}

int rc_dispatch(rc_session *s, const rc_req_hdr *h, const void *p)
{
    int status = rc_validate_request(s, h, p);
    if (status) {
        rc_session_error(s, h->op, status, error_size(h, p));
        return rc_reply(s->fd, status, NULL, 0) == 0;
    }
    if (h->op == OP_BYE) return 0;
    if (h->op == OP_HELLO) {
        uint32_t pid;
        memcpy(&pid, p, sizeof pid);
        rc_session_set_pid(s, pid);
        s->greeted = 1;
        return rc_reply(s->fd, RC_SUCCESS, NULL, 0) == 0;
    }

    void *output = NULL, *slots = NULL;
    size_t output_size = 0;
    uint64_t pointer = 0;
    uint32_t module_id = 0;
    struct { uint32_t count, pad; uint64_t sizes[RC_MAX_PARAMS]; } metadata = {0};
    rc_launch_hdr launch = {0};
    void *params[RC_MAX_PARAMS] = {0};
    rc_resources *r = &s->resources;

    /* Host allocation and socket I/O never hold the scheduler's mutex. */
    if (h->op == OP_MEMCPY_D2H) {
        output_size = (size_t)u64_at(p, 8);
        output = malloc(output_size ? output_size : 1);
        if (!output) return rc_reply(s->fd, RC_OUT_OF_MEMORY, NULL, 0) == 0;
    }
    if (h->op == OP_LAUNCH) {
        memcpy(&launch, p, sizeof launch);
        rc_function *f = &r->functions[launch.func_id];
        size_t packed, scratch;
        if (rc_argument_layout(f, &packed, &scratch)) return rc_reply(s->fd, RC_INVALID_VALUE, NULL, 0) == 0;
        slots = malloc(scratch ? scratch : 1);
        if (!slots) return rc_reply(s->fd, RC_OUT_OF_MEMORY, NULL, 0) == 0;
        size_t offset = 0, source = sizeof launch;
        for (uint32_t i = 0; i < f->nparams; ++i) {
            params[i] = (char *)slots + offset;
            memcpy(params[i], (const char *)p + source, (size_t)f->sizes[i]);
            source += (size_t)f->sizes[i];
            offset += ((size_t)f->sizes[i] + 15) & ~(size_t)15;
        }
    }

    rc_job job;
    if (rc_session_job_begin(s, &job, 0)) {
        free(slots); free(output);
        rc_reply(s->fd, RC_INITIALIZATION_ERROR, NULL, 0);
        return 0;
    }
    switch (h->op) {
    case OP_MALLOC: {
        uint64_t size = u64_at(p, 0);
        if (size) status = rc_gpu_malloc(size, &pointer);
        if (!status && size && rc_resource_track(r, pointer, size)) {
            rc_gpu_free(pointer);
            status = RC_OUT_OF_MEMORY;
        }
        break;
    }
    case OP_FREE:
        pointer = u64_at(p, 0);
        if (pointer) {
            status = rc_gpu_free(pointer);
            if (!status) rc_resource_remove(r, pointer);
        }
        break;
    case OP_MEMCPY_H2D:
        status = rc_gpu_h2d(u64_at(p, 0), (const char *)p + 8, (size_t)h->len - 8);
        break;
    case OP_MEMCPY_D2H:
        status = rc_gpu_d2h(output, u64_at(p, 0), output_size);
        break;
    case OP_MEMCPY_D2D:
        status = rc_gpu_d2d(&s->gpu, u64_at(p, 0), u64_at(p, 8), (size_t)u64_at(p, 16));
        break;
    case OP_MEMSET:
        status = rc_gpu_memset(&s->gpu, u64_at(p, 0), (unsigned char)u64_at(p, 16), (size_t)u64_at(p, 8));
        break;
    case OP_REGISTER_FATBIN: {
        void *module = NULL;
        status = rc_gpu_module(p, &module);
        if (!status) {
            module_id = r->nmodules;
            r->modules[r->nmodules++] = module;
        }
        break;
    }
    case OP_REGISTER_FUNC: {
        uint32_t ids[2];
        memcpy(ids, p, sizeof ids);
        rc_function f = {0};
        status = rc_gpu_function(r->modules[ids[0]], (const char *)p + 8, &f);
        if (!status) {
            f.module_id = ids[0];
            r->functions[ids[1]] = f;
            metadata.count = f.nparams;
            memcpy(metadata.sizes, f.sizes, f.nparams * sizeof(uint64_t));
        }
        break;
    }
    case OP_LAUNCH:
        status = rc_gpu_launch(&s->gpu, &r->functions[launch.func_id], &launch, params);
        break;
    case OP_SYNC: break;
    default: status = RC_INVALID_VALUE; break;
    }
    /* A successful launch only enqueues work. Keep the token through stream completion,
     * even when an operation reports an error. Failed contexts are then retired. */
    int completion = rc_gpu_sync(&s->gpu);
    if (!status) status = completion;
    if (status) s->failed = 1;
    rc_session_job_done(s, &job);
    rc_local_monitor_job(s->id, rc_operation_name(h->op), status,
                         job.started_ns - job.queued_ns, job.finished_ns - job.started_ns);
    if (status) rc_session_error(s, h->op, status, error_size(h, p));
    free(slots);

    const void *reply_data = NULL;
    size_t reply_size = 0;
    if (!status) {
        switch (h->op) {
        case OP_MALLOC: reply_data = &pointer; reply_size = sizeof pointer; break;
        case OP_REGISTER_FATBIN: reply_data = &module_id; reply_size = sizeof module_id; break;
        case OP_REGISTER_FUNC: reply_data = &metadata; reply_size = 8 + metadata.count * sizeof(uint64_t); break;
        case OP_MEMCPY_D2H: reply_data = output; reply_size = output_size; break;
        default: break;
        }
    }
    int sent = rc_reply(s->fd, status, reply_data, reply_size);
    free(output);
    return sent == 0 && !s->failed;
}
