#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../../server/resource.h"

int main(void)
{
    rc_resources *a = malloc(sizeof *a), *b = malloc(sizeof *b);
    assert(a && b);
    rc_resources_init(a, 100);
    rc_resources_init(b, 100);
    assert(rc_resource_track(a, 1000, 60) == 0);
    assert(rc_resource_contains(a, 1010, 50));
    assert(!rc_resource_contains(a, 1010, 51));
    assert(rc_resource_contains(a, 1060, 0));
    assert(!rc_resource_contains(a, 1060, 1));
    assert(!rc_resource_contains(a, UINT64_MAX - 1, 10));
    assert(!rc_resource_contains(a, 999, 1));
    assert(!rc_resource_contains(b, 1000, 1));
    assert(!rc_resource_find(a, 1001));
    assert(rc_resource_remove(a, 1001) == -1);
    assert(rc_resource_track(a, 1050, 10) == -1); /* overlap */
    assert(!rc_resource_can_allocate(a, 41));
    assert(rc_resource_track(a, 2000, 40) == 0);
    assert(a->used == 100);
    assert(!rc_resource_can_allocate(a, 1));
    assert(rc_resource_remove(a, 1000) == 0);
    assert(rc_resource_remove(a, 1000) == -1);
    assert(a->used == 40);
    assert(rc_resource_track(a, UINT64_MAX - 4, 8) == -1);
    rc_resources_init(a, UINT64_MAX);
    for (uint64_t i = 0; i < RC_MAX_ALLOCS; ++i)
        assert(rc_resource_track(a, 1 + i * 2, 1) == 0);
    assert(!rc_resource_can_allocate(a, 1));
    assert(rc_resource_track(a, 1000000, 1) == -1);

    rc_function f = {0};
    f.nparams = 2; f.sizes[0] = 8; f.sizes[1] = 4;
    size_t packed = 0, scratch = 0;
    assert(rc_argument_layout(&f, &packed, &scratch) == 0);
    assert(packed == 12 && scratch == 32);
    f.sizes[1] = UINT64_MAX;
    assert(rc_argument_layout(&f, &packed, &scratch) == -1);
    f.sizes[1] = RC_MAX_ARG_BYTES;
    assert(rc_argument_layout(&f, &packed, &scratch) == -1);
    f.nparams = RC_MAX_PARAMS + 1;
    assert(rc_argument_layout(&f, &packed, &scratch) == -1);
    free(a); free(b);
    puts("test_resource: PASS");
    return 0;
}
