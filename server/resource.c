#include <string.h>
#include "resource.h"

void rc_resources_init(rc_resources *r, uint64_t quota)
{
    memset(r, 0, sizeof *r);
    r->quota = quota;
}

int rc_resource_can_allocate(const rc_resources *r, uint64_t size)
{
    return size && size <= SIZE_MAX && r->nallocs < RC_MAX_ALLOCS &&
           r->used <= r->quota && size <= r->quota - r->used;
}

int rc_resource_track(rc_resources *r, uint64_t base, uint64_t size)
{
    if (!base || size > UINT64_MAX - base || !rc_resource_can_allocate(r, size))
        return -1;
    for (size_t i = 0; i < r->nallocs; ++i) {
        const rc_allocation *a = &r->allocations[i];
        if (base < a->base + a->size && a->base < base + size) return -1;
    }
    r->allocations[r->nallocs++] = (rc_allocation){base, size};
    r->used += size;
    return 0;
}

const rc_allocation *rc_resource_find(const rc_resources *r, uint64_t base)
{
    for (size_t i = 0; i < r->nallocs; ++i)
        if (r->allocations[i].base == base) return &r->allocations[i];
    return NULL;
}

int rc_resource_contains(const rc_resources *r, uint64_t ptr, uint64_t count)
{
    for (size_t i = 0; i < r->nallocs; ++i) {
        const rc_allocation *a = &r->allocations[i];
        if (ptr >= a->base) {
            uint64_t offset = ptr - a->base;
            /* Permit one-past only for a zero-byte operation. Never add ptr+count. */
            if (offset <= a->size && count <= a->size - offset) return 1;
        }
    }
    return 0;
}

int rc_resource_remove(rc_resources *r, uint64_t base)
{
    for (size_t i = 0; i < r->nallocs; ++i) {
        if (r->allocations[i].base == base) {
            r->used -= r->allocations[i].size;
            r->allocations[i] = r->allocations[--r->nallocs];
            return 0;
        }
    }
    return -1;
}

int rc_argument_layout(const rc_function *f, size_t *packed, size_t *scratch)
{
    size_t total = 0, slots = 0;
    if (f->nparams > RC_MAX_PARAMS) return -1;
    for (uint32_t i = 0; i < f->nparams; ++i) {
        uint64_t n = f->sizes[i];
        if (!n || n > RC_MAX_ARG_BYTES || n > SIZE_MAX - 15) return -1;
        size_t aligned = ((size_t)n + 15) & ~(size_t)15;
        if (n > RC_MAX_ARG_BYTES - total || aligned > SIZE_MAX - slots) return -1;
        total += (size_t)n;
        slots += aligned;
    }
    *packed = total;
    *scratch = slots;
    return 0;
}
