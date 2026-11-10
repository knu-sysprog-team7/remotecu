CUDA_HOME ?= /usr/local/cuda
NVCC      ?= $(CUDA_HOME)/bin/nvcc
ARCH      ?= sm_86   # RTX 3060(Ampere). 서버 GPU에 맞춰 바꿀 것. 비우면 nvcc 기본값(PTX JIT 필요)

# 클라이언트 머신: make client      (CUDA 헤더 불필요)
# 서버 머신:      make server
# 예제 앱:        make example     (nvcc 필요, -cudart shared 필수)

all: client server example

client: libremotecuda.so
server: rcuda-server
example: vecadd

libremotecuda.so: client/libremotecuda.c protocol.h
	gcc -O2 -Wall -shared -fPIC -o $@ client/libremotecuda.c -lpthread

rcuda-server: server/server.c protocol.h
	gcc -O2 -Wall -I$(CUDA_HOME)/include -o $@ server/server.c \
	    -L$(CUDA_HOME)/lib64 -lcudart -lcuda -lpthread

vecadd: tests/vecadd.cu
	$(NVCC) -cudart shared $(if $(strip $(ARCH)),-arch=$(ARCH)) -o $@ tests/vecadd.cu

clean:
	rm -f libremotecuda.so rcuda-server vecadd

.PHONY: all client server example clean
