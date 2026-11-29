CUDA_HOME ?= /usr/local/cuda
NVCC      ?= $(CUDA_HOME)/bin/nvcc
ARCH      ?= sm_86
CC        ?= gcc
PYTHON    ?= python3
CPPFLAGS  ?=
CFLAGS    ?= -O2 -g -Wall -Wextra
LDFLAGS   ?=
SERVER_FLAGS = -std=c11 -D_POSIX_C_SOURCE=200809L -pthread
SERVER_CORE = server/connection.c server/session.c server/dispatch.c server/resource.c server/scheduler.c server/local_monitor.c
SERVER_HEADERS = $(wildcard server/*.h) protocol.h common/io.h common/monitor_format.h
TEST_FLAGS = $(SERVER_FLAGS) -UNDEBUG
# -U_FORTIFY_SOURCE: Ubuntu gcc가 -O1 이상에서 켜는 fortify는 recv를 <bits/socket2.h>의 inline 함수로
# 바꾼다. 그러면 -Drecv 매크로가 그 inline 함수의 이름만 바꾸고, 본문은 진짜 libc recv를 불러 모의 소켓을 건너뛴다.
MOCK_IO_FLAGS = -U_FORTIFY_SOURCE -Dsend=rc_test_send -Drecv=rc_test_recv

all: client server example top
client: libremotecuda.so
server: rcuda-server
example: vecadd
top: rcuda-top

CLIENT_SRCS = client/connection.c client/error.c client/registry.c client/memory.c client/launch.c client/device.c client/metrics.c
CLIENT_HEADERS = $(wildcard client/*.h) protocol.h common/io.h common/monitor.h common/process_identity.h

# -fvisibility=hidden: EXPORT 표시한 CUDA 함수만 공개하고 내부 rc_* 함수는 숨긴다.
libremotecuda.so: $(CLIENT_SRCS) $(CLIENT_HEADERS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -fvisibility=hidden $(LDFLAGS) -shared -fPIC -o $@ $(CLIENT_SRCS) -pthread

rcuda-server: server/main.c server/monitor.c server/gpu.c $(SERVER_CORE) $(SERVER_HEADERS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SERVER_FLAGS) -I$(CUDA_HOME)/include $(LDFLAGS) -o $@ server/main.c server/monitor.c server/gpu.c $(SERVER_CORE) -L$(CUDA_HOME)/lib64 -lcuda

# 모니터(curses). CUDA 없이 빌드된다.
rcuda-top: tools/rcuda-top.c protocol.h common/monitor.h common/io.h common/monitor_format.h common/process_identity.h tui/theme.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -D_XOPEN_SOURCE_EXTENDED -o $@ tools/rcuda-top.c -lncursesw

vecadd: tests/vecadd.cu
	$(NVCC) -cudart shared $(if $(strip $(ARCH)),-arch=$(ARCH)) -o $@ tests/vecadd.cu

.test-bin:
	mkdir -p $@

.test-bin/test_resource: tests/server/test_resource.c server/resource.c $(SERVER_HEADERS) | .test-bin
	$(CC) $(CPPFLAGS) $(CFLAGS) $(TEST_FLAGS) $(LDFLAGS) -o $@ tests/server/test_resource.c server/resource.c

.test-bin/test_scheduler: tests/server/test_scheduler.c server/scheduler.c $(SERVER_HEADERS) | .test-bin
	$(CC) $(CPPFLAGS) $(CFLAGS) $(TEST_FLAGS) $(LDFLAGS) -o $@ tests/server/test_scheduler.c server/scheduler.c

.test-bin/test_protocol: tests/server/test_protocol.c tests/server/mock_gpu.c tests/server/mock_io.c tests/server/mock_gpu.h tests/server/mock_io.h $(SERVER_CORE) $(SERVER_HEADERS) | .test-bin
	$(CC) $(CPPFLAGS) $(CFLAGS) $(TEST_FLAGS) $(MOCK_IO_FLAGS) $(LDFLAGS) -o $@ tests/server/test_protocol.c tests/server/mock_gpu.c tests/server/mock_io.c $(SERVER_CORE)

test: .test-bin/test_resource .test-bin/test_scheduler .test-bin/test_protocol
	./.test-bin/test_resource
	./.test-bin/test_scheduler
	./.test-bin/test_protocol

.test-bin/rcuda-server-mock: server/main.c server/monitor.c tests/server/mock_gpu.c tests/server/mock_gpu.h $(SERVER_CORE) $(SERVER_HEADERS) | .test-bin
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SERVER_FLAGS) $(LDFLAGS) -o $@ server/main.c server/monitor.c tests/server/mock_gpu.c $(SERVER_CORE)

mock-server: .test-bin/rcuda-server-mock
test-network: client mock-server
	$(PYTHON) tests/server/test_network.py

tui:
	$(MAKE) -C tui

bench/compare: bench/compare.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -std=c11 -o $@ $<

bench/delay_proxy: bench/delay_proxy.c protocol.h common/io.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -std=c11 -o $@ $<

bench/delay_summary: bench/delay_summary.c tui/theme.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -std=c11 -o $@ $< -lncursesw

benchmark: bench/compare bench/delay_proxy

clean:
	$(MAKE) -C tui clean
	rm -f libremotecuda.so rcuda-server rcuda-top vecadd
	rm -f bench/compare bench/delay_proxy bench/delay_summary
	rm -rf .test-bin

.PHONY: all client server example top tui benchmark test mock-server test-network clean
