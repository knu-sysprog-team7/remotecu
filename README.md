# RemoteCU

GPU가 없는 Linux 컴퓨터에서 실행한 CUDA 프로그램을, **코드 수정 없이** 원격 GPU 서버에서 실행하는 CUDA API 원격 실행 시스템이다.
`LD_PRELOAD`로 앱의 CUDA Runtime 호출을 가로채 TCP 메시지로 바꾸고, 서버가 CUDA Driver API로 실행한 뒤 결과를 돌려준다.

```
 CUDA 앱 (vecadd)        libremotecuda.so          rcuda-server              GPU
 ────────────────        ────────────────          ────────────              ───
 cudaMalloc ───────────▶ OP_MALLOC ──── TCP ─────▶ 검사 → FIFO 대기 ───────▶ cuMemAlloc
            ◀─────────── 서버 GPU 주소 ◀──────────  응답
 cudaMemcpy ───────────▶ OP_MEMCPY_H2D/D2H ──────▶ 범위 검사 ─────────────▶ cuMemcpy
 kernel<<<>>> ─────────▶ OP_LAUNCH(커널 ID, 인자) ▶ 인자 풀기 ─────────────▶ cuLaunchKernel
```

## 동작 단계

| 단계 | 앱에서 일어나는 일 | 보내는 요청 | 서버가 하는 일 |
| --- | --- | --- | --- |
| 1 연결 | 첫 CUDA 호출 | `OP_HELLO` | 세션 스레드, CUDA context·stream 생성 |
| 2 커널 등록 | `main()` 전에 nvcc가 넣은 `__cudaRegisterFatBinary/Function` | `OP_REGISTER_FATBIN`, `OP_REGISTER_FUNC` | `cuModuleLoadData`, `cuFuncGetParamInfo`로 인자 크기 응답 |
| 3 할당 | `cudaMalloc` | `OP_MALLOC` | `cuMemAlloc`, 할당 기록 |
| 4 입력 전송 | `cudaMemcpy` H→D | `OP_MEMCPY_H2D` | 범위 검사 후 `cuMemcpyHtoD` |
| 5 커널 실행 | `kernel<<<grid, block>>>(...)` | `OP_LAUNCH` | 2단계 크기대로 인자를 풀어 `cuLaunchKernel` |
| 6 결과 회수 | `cudaMemcpy` D→H | `OP_MEMCPY_D2H` | `cuMemcpyDtoH` 후 데이터 응답 |
| 7 정리 | `cudaFree`, 프로그램 종료 | `OP_FREE`, `OP_BYE` | `cuMemFree`, 남은 메모리·모듈·context 회수 |

## 구성

| 파트 | 경로 | 역할 |
| --- | --- | --- |
| A 클라이언트 | `client/*.c` → `libremotecuda.so` | CUDA 함수와 nvcc가 넣는 숨은 등록·실행 함수를 같은 이름으로 구현. fatbin과 커널 인자를 바이트로 꺼내 전송. 할당 표로 복사 범위를 미리 검사 |
| B 통신 | `protocol.h`, `common/io.h` | 16바이트 고정 헤더 + 본문 메시지 형식. 송수신 계층(아래 표) |
| C 서버 | `server/*.c` → `rcuda-server` | 연결마다 세션 스레드와 전용 context. 요청 검사, FIFO 스케줄러, Driver API 실행, 연결 종료 시 자원 회수 |
| D 모니터링·실험 | `tools/rcuda-top.c`, `tui/`, `bench/` | 서버·클라이언트 상태 화면, 로컬/원격 비교와 지연 조건 측정 도구 |

`common/io.h`의 송수신 계층은 단계별로 개선했다.

| 단계 | 내용 |
| --- | --- |
| v0 | 나뉘어 도착하는 데이터를 끝까지 반복 송수신, `EINTR` 재시도, `MSG_NOSIGNAL` |
| v1~v3 | 16KB 쓰기·읽기 버퍼로 작은 메시지의 send·recv를 한 번씩으로 줄임. 큰 수신은 `MSG_WAITALL`로 앱 버퍼에 직접 |
| v4·v5 | 1MB보다 큰 H2D·D2H 복사를 1MB 조각 요청들로 나눠 전송과 GPU 복사를 겹침. D2H는 조각 요청 4개를 미리 보냄 |
| v6 | 닫힌 연결에 남은 바이트가 같은 fd 번호의 새 연결로 섞이지 않도록 소켓 inode로 연결을 구분 |

서버 내부 설계는 [docs/server-design.md](docs/server-design.md), 모니터링 화면과 측정 도구는 [docs/monitoring.md](docs/monitoring.md)에 있다.

### 지원하는 CUDA API

`cudaMalloc`, `cudaFree`, `cudaMemcpy`(H2H·H2D·D2H·D2D), `cudaMemset`, `cudaDeviceSynchronize`, `cudaDeviceReset`, `cudaGetDeviceCount`, `cudaSetDevice`, `cudaGetLastError`, `cudaPeekAtLastError`, `<<<>>>` 커널 실행(`cudaLaunchKernel`, CUDA 12.8 이상의 `__cudaGetKernel`/`__cudaLaunchKernel` 경로 포함).
stream·event, `cudaMemcpyAsync` 같은 비동기 API, Unified Memory, `-rdc=true`로 빌드한 앱은 지원하지 않는다.

## 빌드와 실행

**요구 사항**

- 서버: Linux x86_64, NVIDIA GPU와 드라이버, CUDA Toolkit 12.4 이상
- 클라이언트 라이브러리: gcc만 있으면 빌드된다(CUDA 헤더 불필요)
- CUDA 앱: 반드시 `nvcc -cudart shared`로 빌드한다. 정적 링크된 cudart는 가로챌 수 없다. 실행하는 컴퓨터에는 GPU와 드라이버가 없어도 되지만, 앱이 링크한 `libcudart.so` 파일은 있어야 한다.

```sh
make                      # libremotecuda.so, rcuda-server, rcuda-top, vecadd
make clean && make ARCH=sm_89   # ARCH(기본 sm_86)는 서버 GPU에 맞춘다. 예: RTX 40 시리즈는 sm_89
```

**서버 (GPU 컴퓨터)**

```sh
./rcuda-server 9999
```

**클라이언트**

```sh
RCUDA_SERVER=<서버 주소>:9999 LD_PRELOAD=./libremotecuda.so ./vecadd
```

`RCUDA_SERVER`를 생략하면 `127.0.0.1:9999`로 접속한다. `LD_PRELOAD` 없이 `./vecadd`만 실행하면 같은 앱이 로컬 GPU에서 그대로 실행된다.

> **보안 주의** 서버에는 인증과 암호화가 없고, 모든 네트워크 인터페이스에서 접속을 받는다.
> 접속한 누구나 서버 GPU에서 임의의 코드를 실행할 수 있으므로, Tailscale 같은 신뢰하는 사설망 안에서만 사용하고
> 공유기 포트포워딩 등으로 인터넷에 공개하지 않는다.

## 테스트

**GPU 없이 (CPU 모의 GPU)**

```sh
make test           # 자원 관리, FIFO 스케줄러, 요청 검증·단편화 I/O·연결 정리 단위 테스트
make test-network   # 모의 서버에 실제 TCP로 접속해 클라이언트 라이브러리와 두 프로세스 검사
```

**실제 GPU**

서버를 먼저 띄운 뒤, 같은 앱을 로컬(가로채기 없이)과 원격으로 각각 실행해 비교한다.

```sh
./rcuda-server 9999 &
RCUDA_SERVER=127.0.0.1:9999 tests/run_client_tests.sh
```

| 앱 | 확인하는 것 |
| --- | --- |
| `vecadd` | 8M 원소 벡터 덧셈 결과가 CPU 계산과 모두 같은지 |
| `client_memory` | 할당·세 방향 복사·memset·해제, 범위를 넘는 복사와 이중 해제의 오류 처리 |
| `client_kernels` | 여러 커널 등록, 인자 크기가 다른 커널, 2·3차원 grid, 동적 shared memory, 잘못된 실행 설정의 오류 |
| `client_threads` | 8스레드 × 50회 동시 호출에서 요청·응답과 결과가 섞이지 않는지 |

### 검증 결과

NVIDIA GeForce RTX 3060, 드라이버 595.99.02, CUDA 13.3, Ubuntu 24.04에서 확인했다.

- `make test`: `test_resource`, `test_scheduler`, `test_protocol` 통과
- `make test-network`: 통과
- `tests/run_client_tests.sh`: 위 4개 앱 모두 로컬·원격 통과(3회 반복)

## 실행 정책과 제한

- **세션**: TCP 연결 하나가 세션 하나다. 세션마다 CUDA context와 stream을 따로 만들고, 연결이 끊기면(정상 종료·비정상 종료 모두) 남은 메모리·모듈·context를 회수한다. 최대 16세션.
- **스케줄링**: 모든 세션의 GPU 작업은 FIFO 대기열 하나로 직렬 실행한다. 작업 하나가 끝나면(세션 context의 모든 작업 완료) 다음 작업을 허용한다. 비선점 방식이라 긴 커널을 중간에 멈추지 않는다.
- **메모리 한도**: 세션마다 서버가 추적하는 GPU 할당 합계 256 MiB, 할당 4096개.
- **메시지 한도**: 서버는 요청 본문과 D2H 응답 하나를 각각 64 MiB까지 받는다. 클라이언트가 1MB보다 큰 복사를 1MB 조각으로 나눠 보내므로, `cudaMemcpy` 한 번의 크기는 이 한도의 영향을 받지 않는다.
- **범위 검사**: 복사·memset 범위는 클라이언트(할당 표)와 서버(세션별 할당 기록)가 모두 검사한다. 다른 세션의 메모리 주소는 서버가 거절한다. `cudaFree`는 할당 시작 주소만 허용한다.
- 상세 제한값은 [server/config.h](server/config.h)에 있다.

## 성능 실험

`bench/compare`로 같은 앱을 로컬 GPU와 원격(loopback TCP)에서 5회씩 실행하고, `bench/delay_proxy`로 요청마다 지연을 더해 네트워크 지연의 영향을 측정했다. 원자료는 [bench/gpu-results/](bench/gpu-results/)에 있다.

| 앱 (`tests/gpu_workloads.cu`) | 내용 | 지연 0 ms | 1 ms | 5 ms | 10 ms |
| --- | --- | --- | --- | --- | --- |
| `vecadd` | 8M 원소 덧셈, 커널 1회 | +3.8% | +8.0% | +34.1% | +57.1% |
| `split` | 같은 덧셈을 커널 100회로 나눔 | +8.5% | +56.1% | +244.1% | +481.6% |
| `matmul` | 1024×1024 행렬 곱 | −43.9% | −44.4% | −15.9% | +14.4% |

값은 전체 실행 시간 기준 원격의 오버헤드(로컬 대비)다. 큰 데이터를 적은 호출로 처리하는 앱은 오버헤드가 작고, 작은 호출이 많은 앱일수록 요청마다 붙는 왕복 지연이 쌓인다. `matmul`은 원격이 로컬보다 짧게 측정되었으며, 원인은 아직 분석하지 않았다.

측정 앱은 `nvcc -cudart shared -arch=sm_86 -o gpu_workloads tests/gpu_workloads.cu`로 빌드한다. 측정 방법은 [docs/monitoring.md](docs/monitoring.md#성능-측정-도구)에 있다.

## 모니터링

```sh
./rcuda-server 9999 --monitor 9998       # 모니터 포트는 127.0.0.1에서만 열린다
./rcuda-top server 127.0.0.1:9998        # 세션, FIFO 순서, 메모리, 대기·실행 시간
./rcuda-top client                       # 이 컴퓨터의 앱이 보내는 CUDA 호출 기록
```

`rcuda-top client`로 호출을 보려면 앱을 `RCUDA_MONITOR` 환경 변수와 함께 실행한다. 화면 조작과 테두리형 화면(`tui/`)은 [docs/monitoring.md](docs/monitoring.md)에 있다.

## 알려진 제한과 향후 과제

- 송수신 계층의 청크 크기(1MB)와 D2H 미리 보내기 개수(4)는 loopback에서 정했다. 지연이 있는 실제 망에서는 다시 확인해야 한다.
- 커널은 세션의 stream 하나에서 실행되며, 앱이 지정한 stream은 무시한다.
- 지원하지 않는 CUDA API를 부르는 앱은 실행할 수 없다(지원 목록은 위 참고).
