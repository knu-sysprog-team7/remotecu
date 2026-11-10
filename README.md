# RemoteCU

GPU가 없는 머신에서 평범한 CUDA 프로그램을 **코드 수정 없이** 실행하고, 실제 연산은 원격 서버의 GPU에서 수행하는 API 원격화(API remoting) 프로젝트입니다. rCUDA와 같은 구조를 학부 교과 지식(시스템프로그래밍, 네트워크프로그래밍, 컴퓨터망, 대규모병렬컴퓨팅)으로 직접 구현합니다.

```
remotecu/
├── protocol.h              # [B] 공용 메시지 규약 (헤더 + payload). 변경 시 전원 리뷰
├── common/                 # [B] 전송·직렬화 공용 코드
├── client/libremotecuda.c  # [A] 클라이언트 가로채기 계층 (LD_PRELOAD 공유 라이브러리)
├── server/server.c         # [C] 서버 데몬 + 스케줄러 훅 + GPU 실행 엔진
├── tests/vecadd.cu         # [D] 테스트용 CUDA 앱
├── bench/                  # [D] 벤치마크, netem 실험
├── docs/                   # 프로토콜 문서, 발표 자료
└── Makefile
```

## 빌드와 실행

**서버 (GPU 머신, CUDA 12.4 이상)**
```bash
make server
./rcuda-server 9999
```

**클라이언트**
```bash
make client                       # gcc만 있으면 됨
make example                      # nvcc 필요 (서버에서 빌드 후 복사해도 됨)
RCUDA_SERVER=<서버IP>:9999 LD_PRELOAD=./libremotecuda.so ./vecadd
```
처음엔 서버 한 대에서 `RCUDA_SERVER=127.0.0.1:9999`로 클라이언트와 서버를 같이 띄워 디버깅하는 것을 추천합니다. 서버 터미널에 단계별 로그가 찍힙니다.

## 1~7단계와 코드 위치

| 단계 | 클라이언트 (`libremotecuda.c`) | 서버 (`server.c`) |
|---|---|---|
| 1. 연결 | `connect_locked()` — 첫 CUDA 호출 시 자동 연결, `OP_HELLO` | `main()`의 `accept()`, 클라이언트당 스레드 |
| 2. 커널 등록 | `__cudaRegisterFatBinary`, `__cudaRegisterFunction` | `cuModuleLoadData`, `cuModuleGetFunction`, `cuFuncGetParamInfo` |
| 3. 메모리 할당 | `cudaMalloc` | `OP_MALLOC` → `cudaMalloc` |
| 4. 입력 전송 | `cudaMemcpy(H2D)` | `OP_MEMCPY_H2D` |
| 5. 커널 실행 | `__cudaPush/PopCallConfiguration`, `cudaLaunchKernel`, `__cudaGetKernel`/`__cudaLaunchKernel` | `OP_LAUNCH` → `cuLaunchKernel` |
| 6. 결과 회수 | `cudaMemcpy(D2H)` | `OP_MEMCPY_D2H` |
| 7. 정리 | `cudaFree`, 종료 시 destructor가 `OP_BYE` | `cleanup()` — 남은 메모리·모듈 회수 |

## 핵심 설계 포인트

- **커널 인자 크기 문제**: `cudaLaunchKernel`이 받는 `args`는 "인자를 가리키는 포인터 배열"이라 크기 정보가 없습니다. 2단계에서 서버가 `cuFuncGetParamInfo`로 인자별 크기를 조회해 클라이언트에 알려주고, 클라이언트는 그 크기대로 값을 이어붙여 보냅니다.
- **device 포인터**: 클라이언트는 서버 GPU 주소를 불투명한 값으로 들고만 있다가 다시 서버로 보냅니다. 구조체 안의 포인터도 그대로 동작합니다.
- **두 가지 launch 경로**: CUDA 12.8 이후 nvcc는 `cudaLaunchKernel` 대신 `__cudaGetKernel` + `__cudaLaunchKernel`을 호출하는 코드를 생성합니다. 둘 다 가로챕니다.
- **스케줄러 훅**: `server.c`의 `sched_enter()` / `sched_exit()`가 모든 GPU 작업 직전·직후에 호출됩니다. 멀티테넌트 스케줄링 정책은 여기에 구현합니다.

## 빌드 시 주의: GPU 아키텍처

CUDA Toolkit 버전이 드라이버가 지원하는 버전(`nvidia-smi`의 `CUDA Version`)보다 높으면, PTX를 실행 시점에 컴파일하는 단계에서 실패할 수 있습니다. 서버 GPU용 기계어(SASS)를 직접 넣도록 `-arch`를 지정하세요. Makefile 기본값은 RTX 3060용 `sm_86`입니다. 다른 GPU라면 `make example ARCH=sm_XX`로 바꿉니다.

## 현재 한계 (확장 과제)

- 앱은 반드시 `nvcc -cudart shared`로 빌드해야 함 (기본값인 정적 링크는 가로챌 수 없음)
- `-rdc=true`(separate compilation), `__device__`/`__constant__` 전역 변수, 스트림·이벤트, `cudaMemcpyAsync`, Unified Memory, cuBLAS 등 라이브러리 미지원
- 모든 호출이 동기식 요청-응답 → 작은 호출이 많으면 느림 (batching이 다음 최적화 대상)
- 큰 memcpy를 서버 메모리에 통째로 받음 (청크 단위 스트리밍으로 개선 가능)
- `cudaDeviceSynchronize`가 기기 전체를 동기화 → 클라이언트별 스트림으로 분리 필요
- 인증·암호화 없음: 아무나 접속해 GPU에서 코드를 실행할 수 있으므로 **랩 내부망에서만 쓰거나 SSH 터널로 접속**할 것

## 검증 상태

- 클라이언트/서버 모두 CUDA 12.9 헤더 기준으로 컴파일 확인
- 소켓·프로토콜 계층(연결, 3MB 전송 왕복, 에러 전달, 종료 처리)은 mock 서버로 동작 확인
- **실제 GPU에서의 end-to-end 실행(`vecadd` PASS)은 아직 미검증** — 서버 머신에서 첫 테스트 필요
