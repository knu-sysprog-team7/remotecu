#ifndef RC_RESOURCE_H
#define RC_RESOURCE_H

#include <stddef.h>
#include <stdint.h>
#include "../protocol.h"
#include "config.h"

typedef struct { uint64_t base, size; } rc_allocation;
typedef struct {
    void *handle;
    uint32_t module_id, nparams;
    uint64_t sizes[RC_MAX_PARAMS];
} rc_function;
typedef struct {
    rc_allocation allocations[RC_MAX_ALLOCS];
    size_t nallocs;
    uint64_t used, quota;
    void *modules[RC_MAX_MODULES];
    uint32_t nmodules;
    rc_function functions[RC_MAX_FUNCS];
} rc_resources;

void rc_resources_init(rc_resources *r, uint64_t quota);
int rc_resource_can_allocate(const rc_resources *r, uint64_t size);
int rc_resource_track(rc_resources *r, uint64_t base, uint64_t size);
const rc_allocation *rc_resource_find(const rc_resources *r, uint64_t base);
int rc_resource_contains(const rc_resources *r, uint64_t ptr, uint64_t count);
int rc_resource_remove(rc_resources *r, uint64_t base);
/* Checked sum and 16-byte slot layout for the existing packed argument wire format. */
int rc_argument_layout(const rc_function *f, size_t *packed, size_t *scratch);

#endif
