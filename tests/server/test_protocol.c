#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../../common/io.h"
#include "../../server/connection.h"
#include "../../server/dispatch.h"
#include "mock_gpu.h"
#include "mock_io.h"

static void frame(int fd, uint32_t op, const void *p, size_t size)
{
    rc_req_hdr h = {op, 0, size};
    rc_mock_io_input(fd, &h, sizeof h);
    if (size) rc_mock_io_input(fd, p, size);
}

static int valid(rc_session *s, uint32_t op, const void *p, size_t n)
{
    rc_req_hdr h = {op, 0, n};
    return rc_validate_request(s, &h, p);
}

static void validation(void)
{
    rc_scheduler scheduler;
    assert(!rc_scheduler_init(&scheduler));
    rc_session *s = malloc(sizeof *s);
    assert(s);
    rc_session_init(s, 0, 1, &scheduler);
    uint64_t a[3] = {1000, 10, 0};
    assert(valid(s, OP_MALLOC, a, 8) == RC_INVALID_VALUE);
    uint32_t pid = 1;
    assert(!valid(s, OP_HELLO, &pid, 4));
    s->greeted = 1;
    assert(valid(s, OP_HELLO, &pid, 4) == RC_INVALID_VALUE);
    for (uint32_t op = OP_HELLO; op <= OP_SYNC; ++op) {
        rc_req_hdr h = {op, 0, UINT64_MAX};
        assert(rc_validate_header(&h) == RC_INVALID_VALUE);
    }
    rc_req_hdr h = {999, 0, 0};
    assert(rc_validate_header(&h) == RC_INVALID_VALUE);
    h = (rc_req_hdr){OP_SYNC, 1, 0};
    assert(rc_validate_header(&h) == RC_INVALID_VALUE);
    h = (rc_req_hdr){OP_SYNC, 0, 1};
    assert(rc_validate_header(&h) == RC_INVALID_VALUE);
    assert(valid(s, OP_FREE, a, 7) == RC_INVALID_VALUE);
    assert(valid(s, OP_MALLOC, NULL, 8) == RC_INVALID_VALUE);
    a[0] = RC_MEMORY_QUOTA + 1;
    assert(valid(s, OP_MALLOC, a, 8) == RC_OUT_OF_MEMORY);
    assert(!rc_resource_track(&s->resources, 1000, 32));
    a[0] = 1004; a[1] = 28;
    assert(!valid(s, OP_MEMCPY_D2H, a, 16));
    a[1] = 29;
    assert(valid(s, OP_MEMCPY_D2H, a, 16) == RC_INVALID_VALUE);
    a[1] = RC_MAX_RESPONSE + 1;
    assert(valid(s, OP_MEMCPY_D2H, a, 16) == RC_INVALID_VALUE);
    a[0] = 1001;
    assert(valid(s, OP_FREE, a, 8) == RC_INVALID_VALUE);
    a[0] = 1000;
    assert(!valid(s, OP_FREE, a, 8));
    assert(!rc_resource_remove(&s->resources, 1000));
    assert(valid(s, OP_FREE, a, 8) == RC_INVALID_VALUE);
    assert(!rc_resource_track(&s->resources, 1000, 32));
    a[0] = 1000; a[1] = 9000; a[2] = 1;
    assert(valid(s, OP_MEMCPY_D2D, a, 24) == RC_INVALID_VALUE);
    a[1] = 32; a[2] = UINT64_MAX;
    assert(valid(s, OP_MEMSET, a, 24) == RC_INVALID_VALUE);

    unsigned char fat[17] = {0x50,0xed,0x55,0xba,1,0,16,0,1};
    assert(!valid(s, OP_REGISTER_FATBIN, fat, sizeof fat));
    fat[8] = 2;
    assert(valid(s, OP_REGISTER_FATBIN, fat, sizeof fat) == RC_INVALID_VALUE);
    fat[8] = 1; fat[6] = 0xff;
    assert(valid(s, OP_REGISTER_FATBIN, fat, sizeof fat) == RC_INVALID_VALUE);
    unsigned char registration[16] = {0};
    memcpy(registration + 8, "vec_add", 8);
    assert(valid(s, OP_REGISTER_FUNC, registration, 16) == RC_INVALID_VALUE);
    s->resources.nmodules = 1;
    s->resources.modules[0] = s;
    assert(!valid(s, OP_REGISTER_FUNC, registration, 16));
    registration[15] = 'x';
    assert(valid(s, OP_REGISTER_FUNC, registration, 16) == RC_INVALID_VALUE);
    registration[15] = 0; registration[9] = 0;
    assert(valid(s, OP_REGISTER_FUNC, registration, 16) == RC_INVALID_VALUE);
    rc_launch_hdr launch = {0, {1,1,1}, {1,1,1}, 0, 0};
    assert(valid(s, OP_LAUNCH, &launch, sizeof launch) == RC_INVALID_FUNCTION);
    s->resources.functions[0].handle = s;
    assert(!valid(s, OP_LAUNCH, &launch, sizeof launch));
    launch.block[0] = UINT32_MAX;
    assert(valid(s, OP_LAUNCH, &launch, sizeof launch) == RC_INVALID_VALUE);
    launch.block[0] = 1; launch.grid[2] = 0;
    assert(valid(s, OP_LAUNCH, &launch, sizeof launch) == RC_INVALID_VALUE);
    launch.grid[2] = 1; launch.nparams = 1;
    assert(valid(s, OP_LAUNCH, &launch, sizeof launch) == RC_INVALID_VALUE);
    free(s);
    rc_scheduler_destroy(&scheduler);
}

static void transport_and_cleanup(void)
{
    rc_scheduler scheduler;
    assert(!rc_scheduler_init(&scheduler));
    uint32_t pid = 1;
    uint64_t size = 32;
    unsigned char fat[17] = {0x50,0xed,0x55,0xba,1,0,16,0,1};
    for (int scenario = 0; scenario < 5; ++scenario) {
        rc_mock_io_reset(0);
        frame(0, OP_HELLO, &pid, 4);
        frame(0, OP_MALLOC, &size, 8);
        frame(0, OP_REGISTER_FATBIN, fat, sizeof fat);
        if (scenario == 0) frame(0, OP_BYE, NULL, 0); /* normal exit */
        if (scenario == 2) {
            rc_req_hdr partial = {OP_MEMCPY_H2D, 0, 16};
            rc_mock_io_input(0, &partial, sizeof partial);
            rc_mock_io_input(0, &size, 8); /* EOF during payload */
        }
        if (scenario == 3) rc_mock_io_fail_send(0, 1); /* send returns zero */
        if (scenario == 4) rc_mock_fail_sync();
        rc_connection_serve(0, (uint64_t)scenario, &scheduler);
        assert(!rc_mock_live_allocations());
        assert(!rc_mock_live_modules());
        assert(!rc_mock_live_contexts());
        unsigned char output[1024];
        size_t n = rc_mock_io_output(0, output, sizeof output);
        if (scenario < 3) {
            assert(n == 3 * sizeof(rc_resp_hdr) + 12);
            rc_resp_hdr response;
            memcpy(&response, output + sizeof(rc_resp_hdr), sizeof response);
            assert(response.status == RC_SUCCESS && response.len == 8);
        }
        if (scenario == 3) assert(n == 0);
        if (scenario == 4) {
            rc_resp_hdr response;
            memcpy(&response, output + sizeof(rc_resp_hdr), sizeof response);
            assert(response.status == RC_UNKNOWN && response.len == 0);
        }
    }
    rc_mock_io_reset(0);
    rc_req_hdr excessive = {OP_REGISTER_FATBIN, 0, RC_MAX_PAYLOAD + 1};
    rc_mock_io_input(0, &excessive, sizeof excessive);
    rc_connection_serve(0, 10, &scheduler);
    rc_resp_hdr response;
    assert(rc_mock_io_output(0, &response, sizeof response) == sizeof response);
    assert(response.status == RC_INVALID_VALUE && !rc_mock_live_contexts());

    rc_mock_io_reset(0);
    char message[] = "fragmented transport";
    rc_mock_io_input(0, message, sizeof message);
    char received[sizeof message];
    assert(!rc_recv_all(0, received, sizeof received));
    assert(!memcmp(message, received, sizeof message));
    assert(rc_recv_all(0, received, 1) == -1 && errno == ECONNRESET);
    rc_mock_io_reset(0);
    rc_mock_io_fail_send(0, 1);
    assert(rc_send_all(0, message, sizeof message) == -1 && errno == EPIPE);
    rc_mock_io_reset(0);
    rc_mock_io_fail_send(0, 0);
    assert(rc_send_all(0, message, sizeof message) == -1);
    rc_scheduler_destroy(&scheduler);
}

static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static int second_started;
static rc_scheduler completion_scheduler;

static void *launch_client(void *unused)
{
    (void)unused;
    rc_session *s = calloc(1, sizeof *s);
    assert(s);
    rc_session_init(s, 1, 20, &completion_scheduler);
    assert(!rc_session_open(s)); s->greeted = 1;
    uint64_t pointers[3];
    for (int i = 0; i < 3; ++i) {
        assert(!rc_gpu_malloc(4 * sizeof(float), &pointers[i]));
        assert(!rc_resource_track(&s->resources, pointers[i], 4 * sizeof(float)));
        float values[4] = {1,2,3,4};
        assert(!rc_gpu_h2d(pointers[i], values, sizeof values));
    }
    void *module = NULL;
    assert(!rc_gpu_module("mock", &module));
    s->resources.modules[s->resources.nmodules++] = module;
    assert(!rc_gpu_function(module, "vec_add", &s->resources.functions[0]));
    rc_launch_hdr launch = {0, {1,1,1}, {4,1,1}, 0, 4};
    unsigned char payload[sizeof launch + 28];
    memcpy(payload, &launch, sizeof launch);
    memcpy(payload + sizeof launch, pointers, 24);
    int count = 4;
    memcpy(payload + sizeof launch + 24, &count, 4);
    rc_req_hdr h = {OP_LAUNCH, 0, sizeof payload};
    assert(rc_dispatch(s, &h, payload));
    float output[4];
    assert(!rc_gpu_d2h(output, pointers[2], sizeof output));
    for (int i = 0; i < 4; ++i) assert(output[i] == (float)(2 * (i + 1)));
    rc_session_cleanup(s); free(s);
    return NULL;
}

static void *second_client(void *unused)
{
    (void)unused;
    rc_session *s = calloc(1, sizeof *s); assert(s);
    rc_session_init(s, 2, 21, &completion_scheduler);
    assert(!rc_session_open(s));
    s->greeted = 1;
    uint64_t bytes = 16;
    rc_req_hdr allocation = {OP_MALLOC, 0, sizeof bytes};
    assert(rc_dispatch(s, &allocation, &bytes));
    uint64_t operation[3] = {s->resources.allocations[0].base, bytes, 0x5a};
    rc_req_hdr fill = {OP_MEMSET, 0, sizeof operation};
    assert(rc_dispatch(s, &fill, operation));
    unsigned char result[16];
    assert(!rc_gpu_d2h(result, operation[0], sizeof result));
    for (size_t i = 0; i < sizeof result; ++i) assert(result[i] == 0x5a);
    pthread_mutex_lock(&gate); second_started = 1; pthread_mutex_unlock(&gate);
    rc_session_cleanup(s); free(s);
    return NULL;
}

static void completion_barrier(void)
{
    assert(!rc_scheduler_init(&completion_scheduler));
    rc_mock_io_reset(1); rc_mock_io_reset(2);
    rc_mock_hold_completion(1);
    pthread_t first, second;
    assert(!pthread_create(&first, NULL, launch_client, NULL));
    rc_mock_wait_launch(); /* cuLaunchKernel-equivalent already returned. */
    assert(!pthread_create(&second, NULL, second_client, NULL));
    int queued = 0;
    for (int i = 0; i < 5000; ++i) {
        pthread_mutex_lock(&completion_scheduler.mutex);
        queued = completion_scheduler.head != NULL;
        if (queued) assert(completion_scheduler.active != NULL);
        pthread_mutex_unlock(&completion_scheduler.mutex);
        if (queued) break;
        struct timespec t = {0, 1000000}; nanosleep(&t, NULL);
    }
    assert(queued);
    pthread_mutex_lock(&gate); assert(!second_started); pthread_mutex_unlock(&gate);
    rc_mock_hold_completion(0);
    assert(!pthread_join(first, NULL)); assert(!pthread_join(second, NULL));
    assert(second_started && !rc_mock_live_contexts() && !rc_mock_live_allocations());
    rc_scheduler_destroy(&completion_scheduler);
}

int main(void)
{
    validation();
    transport_and_cleanup();
    completion_barrier();
    puts("test_protocol: PASS (validation, fragmented I/O, cleanup, GPU completion barrier)");
    return 0;
}
