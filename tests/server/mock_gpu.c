#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../server/gpu.h"
#include "mock_gpu.h"

typedef struct memory { void *ptr; struct memory *next; } memory;
typedef struct module { struct module *next; } module;
typedef struct {
    memory *allocations;
    module *modules;
    uint64_t args[3];
    int count, pending;
} mock_context;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static pthread_once_t once = PTHREAD_ONCE_INIT;
static pthread_key_t key;
static size_t allocations, contexts, modules;
static int held, launched, fail_sync;
static void make_key(void) { assert(!pthread_key_create(&key, NULL)); }
static mock_context *current(void) { pthread_once(&once, make_key); return pthread_getspecific(key); }

void rc_mock_hold_completion(int hold)
{
    pthread_mutex_lock(&lock);
    held = hold; if (hold) launched = 0;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&lock);
}

void rc_mock_wait_launch(void)
{
    pthread_mutex_lock(&lock);
    while (!launched) pthread_cond_wait(&changed, &lock);
    pthread_mutex_unlock(&lock);
}

void rc_mock_fail_sync(void)
{
    pthread_mutex_lock(&lock); fail_sync = 1; pthread_mutex_unlock(&lock);
}

#define COUNTER(fn, value) size_t fn(void) { \
    pthread_mutex_lock(&lock); size_t n = value; pthread_mutex_unlock(&lock); return n; }
COUNTER(rc_mock_live_allocations, allocations)
COUNTER(rc_mock_live_contexts, contexts)
COUNTER(rc_mock_live_modules, modules)

int rc_gpu_init(void) { fputs("[MOCK GPU] CPU test backend; no CUDA execution\n", stderr); return 0; }

int rc_gpu_open(rc_gpu *g)
{
    mock_context *c = calloc(1, sizeof *c);
    if (!c) return RC_OUT_OF_MEMORY;
    pthread_once(&once, make_key);
    if (pthread_setspecific(key, c)) { free(c); return RC_INITIALIZATION_ERROR; }
    g->context = c; g->stream = c;
    pthread_mutex_lock(&lock); ++contexts; pthread_mutex_unlock(&lock);
    return 0;
}

int rc_gpu_sync(rc_gpu *g)
{
    mock_context *c = g->context;
    if (!c) return RC_INITIALIZATION_ERROR;
    assert(c == current());
    pthread_mutex_lock(&lock);
    while (c->pending && held) pthread_cond_wait(&changed, &lock);
    int fail = fail_sync; fail_sync = 0;
    pthread_mutex_unlock(&lock);
    if (fail) { c->pending = 0; return RC_UNKNOWN; }
    if (c->pending) {
        float *a = (float *)(uintptr_t)c->args[0], *b = (float *)(uintptr_t)c->args[1];
        float *out = (float *)(uintptr_t)c->args[2];
        for (int i = 0; i < c->count; ++i) out[i] = a[i] + b[i];
        c->pending = 0;
    }
    return 0;
}

int rc_gpu_malloc(uint64_t size, uint64_t *ptr)
{
    mock_context *c = current(); assert(c);
    memory *m = malloc(sizeof *m);
    if (!m) return RC_OUT_OF_MEMORY;
    m->ptr = malloc((size_t)size);
    if (!m->ptr) { free(m); return RC_OUT_OF_MEMORY; }
    m->next = c->allocations; c->allocations = m;
    *ptr = (uintptr_t)m->ptr;
    pthread_mutex_lock(&lock); ++allocations; pthread_mutex_unlock(&lock);
    return 0;
}

int rc_gpu_free(uint64_t ptr)
{
    mock_context *c = current(); assert(c);
    memory **m = &c->allocations;
    while (*m && (uintptr_t)(*m)->ptr != ptr) m = &(*m)->next;
    assert(*m); /* Host-side ownership validation must happen before this call. */
    memory *old = *m; *m = old->next;
    free(old->ptr); free(old);
    pthread_mutex_lock(&lock); --allocations; pthread_mutex_unlock(&lock);
    return 0;
}

void rc_gpu_close(rc_gpu *g, rc_resources *resources)
{
    mock_context *c = g->context;
    if (c) {
        rc_gpu_sync(g);
        while (c->allocations) rc_gpu_free((uintptr_t)c->allocations->ptr);
        while (c->modules) {
            module *old = c->modules; c->modules = old->next; free(old);
            pthread_mutex_lock(&lock); --modules; pthread_mutex_unlock(&lock);
        }
        free(c);
        pthread_setspecific(key, NULL);
        pthread_mutex_lock(&lock); --contexts; pthread_mutex_unlock(&lock);
    }
    memset(g, 0, sizeof *g);
    rc_resources_init(resources, resources->quota);
}

int rc_gpu_h2d(uint64_t dst, const void *src, size_t n) { if (n) memcpy((void *)(uintptr_t)dst, src, n); return 0; }
int rc_gpu_d2h(void *dst, uint64_t src, size_t n) { if (n) memcpy(dst, (void *)(uintptr_t)src, n); return 0; }
int rc_gpu_d2d(rc_gpu *g, uint64_t dst, uint64_t src, size_t n)
{ (void)g; if (n) memmove((void *)(uintptr_t)dst, (void *)(uintptr_t)src, n); return 0; }
int rc_gpu_memset(rc_gpu *g, uint64_t ptr, unsigned char value, size_t n)
{ (void)g; if (n) memset((void *)(uintptr_t)ptr, value, n); return 0; }

int rc_gpu_module(const void *image, void **out)
{
    (void)image;
    mock_context *c = current();
    module *m = malloc(sizeof *m);
    if (!m) return RC_OUT_OF_MEMORY;
    m->next = c->modules; c->modules = m;
    *out = m;
    pthread_mutex_lock(&lock); ++modules; pthread_mutex_unlock(&lock);
    return 0;
}

int rc_gpu_function(void *module_handle, const char *name, rc_function *f)
{
    if (strcmp(name, "vec_add")) return RC_INVALID_FUNCTION;
    memset(f, 0, sizeof *f);
    f->handle = module_handle;
    f->nparams = 4;
    f->sizes[0] = 8; f->sizes[1] = 8; f->sizes[2] = 8; f->sizes[3] = 4;
    return 0;
}

int rc_gpu_launch(rc_gpu *g, const rc_function *f, const rc_launch_hdr *h, void **params)
{
    (void)f; (void)h;
    mock_context *c = g->context;
    for (int i = 0; i < 3; ++i) memcpy(&c->args[i], params[i], 8);
    memcpy(&c->count, params[3], 4);
    c->pending = 1;
    pthread_mutex_lock(&lock);
    launched = 1;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&lock);
    return 0; /* Deliberately does NOT finish the operation. */
}
