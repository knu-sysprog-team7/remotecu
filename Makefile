CUDA_HOME ?= /usr/local/cuda
NVCC      ?= $(CUDA_HOME)/bin/nvcc
ARCH      ?= sm_86
CC        ?= gcc
PYTHON    ?= python3
CPPFLAGS  ?=
CFLAGS    ?= -O2 -g -Wall -Wextra
LDFLAGS   ?=
SERVER_FLAGS = -std=c11 -D_POSIX_C_SOURCE=200809L -pthread
SERVER_CORE = server/connection.c server/session.c server/dispatch.c server/resource.c server/scheduler.c
SERVER_HEADERS = $(wildcard server/*.h) protocol.h common/io.h
TEST_FLAGS = $(SERVER_FLAGS) -UNDEBUG
MOCK_IO_FLAGS = -Dsend=rc_test_send -Drecv=rc_test_recv

all: client server example
client: libremotecuda.so
server: rcuda-server
example: vecadd

libremotecuda.so: client/libremotecuda.c protocol.h common/io.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -shared -fPIC -o $@ client/libremotecuda.c -pthread

rcuda-server: server/main.c server/gpu.c $(SERVER_CORE) $(SERVER_HEADERS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SERVER_FLAGS) -I$(CUDA_HOME)/include $(LDFLAGS) -o $@ server/main.c server/gpu.c $(SERVER_CORE) -L$(CUDA_HOME)/lib64 -lcuda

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

.test-bin/rcuda-server-mock: server/main.c tests/server/mock_gpu.c tests/server/mock_gpu.h $(SERVER_CORE) $(SERVER_HEADERS) | .test-bin
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SERVER_FLAGS) $(LDFLAGS) -o $@ server/main.c tests/server/mock_gpu.c $(SERVER_CORE)

mock-server: .test-bin/rcuda-server-mock
test-network: client mock-server
	$(PYTHON) tests/server/test_network.py

clean:
	rm -f libremotecuda.so rcuda-server vecadd
	rm -rf .test-bin

.PHONY: all client server example test mock-server test-network clean
