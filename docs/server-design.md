# C 파트 서버 설계

기존 opcode, 요청·응답 구조, REGISTER_FATBIN 및 커널 인자 전달 형식은 유지했다. 이번 구현은 기존 지원 API에 한정하며, Runtime API 전체 지원은 향후 목표다.

## 파일별 책임

| 파일 | 책임 |
| --- | --- |
| `main.c` | 포트 검사, 종료 신호, GPU와 스케줄러 초기화 |
| `config.h` | 세션 수, 메시지 크기, 자원 제한 |
| `connection.c/.h` | 접속 수락, 스레드 등록·회수, 수신 루프, 소켓 종료 |
| `session.c/.h` | 세션 상태, GPU 환경의 생성·정리, 시간 집계 |
| `dispatch.c/.h` | 헤더·본문 검사, opcode 처리, 응답 |
| `gpu.c/.h` | Driver API 호출, 오류 변환, 실행 완료 확인 |
| `resource.c/.h` | 할당 주소·크기·사용량, 모듈과 커널의 소유권 |
| `scheduler.c/.h` | 명시적 FIFO 대기열, 실행 권한, 완료·취소 상태 |
| `common/io.h` | 부분 송수신, EINTR, EOF 처리, 송수신 버퍼링, 1MB 청크 전송, 소켓 inode 확인 (README의 송수신 계층 표 참고) |

기존 `server/server.c`는 삭제했다. 공용 송수신 함수는 `protocol.h`에서 `common/io.h`로 옮겼고, 클라이언트에는 해당 include만 추가했다. wire ABI는 바뀌지 않았다. 공용 함수를 직접 쓰는 새 코드는 `common/io.h`도 포함해야 한다.

## 요청 처리

1. 접속을 수락하고 제한 시간과 TCP_NODELAY를 설정한다. 최대 16개 세션을 허용한다.
2. 세션 스레드가 FIFO 실행 권한을 받아 context와 stream을 만든다.
3. 헤더를 읽고 opcode별 길이와 reserved 필드를 검사한다. 잘못된 헤더는 오류 응답 후 연결을 닫는다. 본문을 읽거나 대량 할당하지 않는다.
4. 본문을 읽고 HELLO 상태, 식별자, 문자열, fatbin 외부 헤더, 인자 크기, 메모리 범위를 검사한다.
5. GPU 요청은 FIFO에 들어간다. 권한을 받은 스레드가 CUDA 호출과 context 동기화를 수행한다.
6. 완료를 확인한 뒤 실행 권한을 반환하고 응답을 보낸다.

HELLO는 최초 한 번만 허용한다. BYE에는 기존 클라이언트와 같이 응답하지 않는다. 본문 검증 오류와 할당량 초과는 오류 응답 후 다음 요청을 받을 수 있다. CUDA 실행 오류는 상태를 응답하고 세션을 정리한다. 수신·응답 실패와 수신 버퍼 할당 실패도 정리 경로로 이어진다. D2H 응답·launch 인자 버퍼의 할당 실패는 GPU 자원에 변화가 없으므로 오류 응답 후 연결을 유지한다.

## Context와 stream

세션마다 전용 Driver context와 `CU_STREAM_NON_BLOCKING` stream 하나를 만든다. 해당 세션의 스레드만 이 context를 사용한다. 모듈, 함수, 할당도 그 context에 속한다. CUDA 12 계열과 13 계열의 `cuCtxCreate` 서명 차이를 조건부 컴파일로 처리했다.

클라이언트는 Runtime API를 가로채지만, 서버 실행부는 **Driver API만 사용**한다. Runtime 상태 코드 헤더는 응답 오류값을 위해 포함한다. 서버에서 Runtime의 primary context를 만들거나 다른 context와 섞지 않으며, libcudart 링크도 필요하지 않다.

커널, D2D 복사, memset은 세션 stream에 제출한다. H2D와 D2H는 일반 호스트 버퍼를 받는 동기 Driver 복사를 context의 NULL stream에서 사용한다. `CU_STREAM_NON_BLOCKING` stream은 NULL stream을 기다리지 않고, pageable H2D 복사는 DMA가 끝나기 전에 반환할 수 있다. 그래서 각 요청 끝에서 `cuStreamSynchronize`가 아니라 `cuCtxSynchronize`로 그 세션 context의 모든 작업이 끝날 때까지 실행 권한을 유지한다. context는 세션 전용이므로 다른 세션의 작업은 기다리지 않는다. OP_SYNC도 같은 방식이다. 기기 전체를 동기화하는 `cudaDeviceSynchronize`는 호출하지 않는다. FIFO 순서를 기다리는 시간은 여전히 발생한다.

이 정책에서는 커널 요청의 응답 시점에 GPU 실행도 끝난다. 일반 CUDA의 비동기 launch보다 동기화가 강하다. 현재 wire에는 클라이언트 stream 식별자가 없으므로 사용자 stream 여러 개를 원격화하지 않는다.

## FIFO와 시간 측정

큐에 실제로 연결된 순서로 GPU 요청을 허용한다. mutex를 먼저 획득한 스레드가 곧 다음 실행자라는 가정은 하지 않는다. 작업 상태는 WAITING, RUNNING, DONE, CANCELLED로 구분한다.

한 번에 작업 하나만 RUNNING이다. `cuLaunchKernel`의 반환은 완료가 아니다. 세션 context의 작업 완료 또는 실행 오류를 확인한 뒤에만 DONE으로 바꾸고 다음 작업을 깨운다. 실패한 context의 남은 자원은 해당 세션의 정리 작업에서 회수한다.

세션 생성·정리도 큐를 통과한다. FIFO는 비선점 방식이며 긴 커널을 강제로 중단하지 않는다. 시간 공정성, 처리량 향상, 커널 실행 시간 제한을 보장하지 않는다.

`CLOCK_MONOTONIC`으로 대기 진입, 실행 시작, 완료 시각을 기록한다. 종료 로그의 `wait_ns`는 실행 권한을 기다린 시간이고 `run_ns`는 Driver 호출과 완료 대기를 포함한 호스트 경과 시간이다. 순수 GPU 커널 시간이나 CUDA event 측정값은 아니다. 소켓 송수신 시간은 실행 시간에 포함하지 않는다.

## 자원 소유권과 제한

기본 제한은 `config.h`에 있다. 메시지·응답·메모리 할당량과 할당·모듈 수는 `CPPFLAGS=-D이름=값`으로 바꿀 수 있다.

| 항목 | 기본값 |
| --- | --- |
| 요청 본문 / D2H 응답 | 각각 64 MiB (클라이언트가 1MB보다 큰 복사를 1MB 조각으로 나눠 보내므로 `cudaMemcpy` 크기는 제한하지 않음) |
| 세션의 추적된 GPU 메모리 | 256 MiB |
| 동시 세션 | 16 |
| 세션의 메모리 할당 / 모듈 / 함수 | 4096 / 64 / 1024 |
| 커널 인자 수 / 합계 크기 | 64 / 32768바이트 |
| 커널 이름 | NUL을 포함해 최대 1024바이트 |
| 소켓 수신·송신 대기 | 각 호출에서 진행이 없는 상태로 최대 60초 |

메모리는 시작 주소와 크기를 함께 기록한다. 복사와 memset은 내부 포인터를 허용하지만, 요청 범위 전체가 그 세션의 할당 안에 있어야 한다. `ptr + count`를 더하지 않고 오프셋과 남은 크기로 검사해 오버플로를 막는다. 0바이트 연산은 유효 범위의 끝 주소도 허용한다. NULL은 0바이트 연산과 free에만 허용한다. 0바이트 malloc은 NULL을 성공 응답한다.

free는 시작 주소만 허용한다. 다른 세션의 포인터, 내부 주소 해제, 중복 해제는 거부한다. 할당 전에 용량과 할당량을 검사하고, 추적 등록이 실패하면 생성한 메모리를 해제한다. D2H 크기는 응답 버퍼 할당 전에 별도로 검사한다. 모듈·함수는 세션 내부 식별자로만 조회하며, 함수 ID의 중복 등록은 거부한다.

256 MiB는 이 서버가 추적한 명시적 메모리 할당의 합이다. context·모듈·드라이버 내부 메모리까지 포함하는 기기 전체 사용량 제한은 아니다. 모듈은 세션 종료 때 해제한다. 기존 wire에는 모듈별 해제 요청이 없다.

일반 인자 바이트에서 포인터를 추측하지 않는다. 호스트 요청의 소유권 검사와 커널의 메모리 접근 검사는 다르다. 공유 primary context에서는 커널이 다른 세션의 주소에 접근할 수 있어 세션별 context를 선택했다. 일반 CUDA의 context 주소 공간 분리를 사용하지만, 임의 GPU 코드에 대한 완전한 보안 격리를 주장하지 않는다. 커널이 자기 context의 메모리를 손상시키거나 GPU를 오래 점유할 수 있고, 드라이버 장애는 다른 context에도 영향을 줄 수 있다. fatbin 내부 형식 검증과 실행은 CUDA 드라이버에 의존한다.

## 잠금과 종료

세션 상태와 자원 표는 담당 스레드 하나만 수정한다. 스케줄러 mutex는 큐·상태 변경과 조건 대기에만 사용한다. 실행 권한을 가진 동안에도 이 mutex 자체는 풀려 있다. 소켓 입력, 응답 전송, CUDA 호출은 이 mutex를 잡지 않는다.

접속 목록 mutex는 스레드 슬롯, fd, 종료 상태를 보호한다. 이 잠금을 잡은 채 스케줄러를 기다리거나 `pthread_join`하지 않는다. worker가 자원을 정리한 뒤 fd를 닫고 완료를 표시한다. 주 스레드가 join한 슬롯만 재사용한다.

BYE, EOF, 잘린 본문, 송수신 실패에서는 담당 스레드가 정리를 수행한다. 이미 큐에 들어간 요청의 도중에 상대가 연결을 끊으면, 그 요청은 실행·완료 확인 후 응답 실패를 통해 종료된다. 별도 감시 스레드로 대기 요청을 즉시 취소하지 않는다. 따라서 큐의 작업이 해제된 세션을 참조하지 않는다.

SIGINT·SIGTERM 처리기는 종료 플래그만 설정한다. 주 루프는 약 100ms 간격으로 이를 확인해 접속 수락을 멈추고, 스케줄러의 일반 대기 작업을 취소하며, 연결 소켓에 shutdown을 호출한다. 실행 중인 작업은 완료를 기다린다. 정리 작업은 종료 상태에서도 허용한다. 모든 worker를 join한 뒤 스케줄러를 파괴한다.

정리 순서는 context 작업 완료 확인 → 남은 메모리 해제 → 모듈 해제 → stream 파괴 → context 파괴다. 개별 해제가 실패해도 context 파괴를 시도하며 Driver 오류 이름·코드·설명을 로그에 남긴다. 손상된 드라이버나 끝나지 않는 커널까지 정상 종료를 보장하지 않는다.

## 빌드와 테스트

운영 대상은 Linux x86_64, little-endian, CUDA Toolkit 12.4 이상과 호환 NVIDIA 드라이버다.

```sh
make client                         # CUDA 헤더 불필요
make server CUDA_HOME=/usr/local/cuda
make example ARCH=sm_86              # 대상 GPU에 맞게 변경, -cudart shared 유지
make test                           # CPU 단위·mock 테스트
make test-network                   # CPU mock 서버 + 실제 TCP + 클라이언트 라이브러리
```

`test_protocol`은 단편화·EINTR·EOF·전송 실패를 주입하는 I/O mock을 사용한다. 실제 세션 루프와 dispatch, 자원 정리, GPU 완료 대기를 실행한다. mock GPU의 launch는 즉시 완료되지 않으며 테스트가 완료를 허용할 때까지 다음 세션이 대기하는지 검사한다. 두 mock 세션에서 서로 다른 계산·메모리 결과도 확인한다. `make test-network`는 별도 TCP 검증이며 CUDA `vecadd.cu` 실행을 대체하지 않는다.

Windows에서는 Linux 서버를 실행하지 않는다. 설치된 Clang과 MinGW C 헤더로 CPU 로직을 확인하는 보조 경로를 제공한다.

```powershell
python tests/server/test_windows.py --clang-bin "Clang과 ld.lld.exe가 있는 디렉터리"
```

이 경로는 Windows mutex·조건 변수·시각 어댑터와 I/O mock을 사용한다. `rc_connection_serve`의 원본 함수 본문을 그대로 컴파일하며 POSIX accept 루프는 실행하지 않는다. Windows용 운영 서버나 실제 pthread 구현을 검증한 결과가 아니다.

실제 GPU 검증은 서버를 실행한 뒤 다음처럼 수행한다.

```sh
./rcuda-server 9999
# 다른 터미널
RCUDA_SERVER=127.0.0.1:9999 LD_PRELOAD=./libremotecuda.so ./vecadd
# 서로 다른 두 프로세스
RCUDA_SERVER=127.0.0.1:9999 LD_PRELOAD=./libremotecuda.so ./vecadd > /tmp/rcuda-a.log &
a=$!
RCUDA_SERVER=127.0.0.1:9999 LD_PRELOAD=./libremotecuda.so ./vecadd > /tmp/rcuda-b.log &
b=$!
wait "$a"; status_a=$?
wait "$b"; status_b=$?
cat /tmp/rcuda-a.log /tmp/rcuda-b.log
test "$status_a" -eq 0 && test "$status_b" -eq 0
```

## 이번 검증 결과와 남은 제한

| 검증 | 실제 결과 |
| --- | --- |
| Win64 CPU 테스트 3종 | resource, scheduler, protocol 모두 PASS. Windows 테스트 어댑터 사용 |
| 할당량·추적 용량·포인터·범위·중복 해제 | CPU 테스트 PASS |
| FIFO 순서·종료 시 대기 취소·GPU 완료 전 권한 유지 | CPU/mock 테스트 PASS |
| 정상 종료·EOF·잘린 본문·응답 실패·GPU 오류 후 회수 | mock 세션 루프에서 PASS, 생존 할당·모듈·context 0 확인 |
| 클라이언트 교차 빌드 | Clang 19, Android x86_64 API 24 대상으로 공유 라이브러리 생성 성공 |
| 서버 core·mock·테스트 구문 검사 | 같은 POSIX 대상에서 `-Wall -Wextra -Werror` 통과 |
| 서버 core 정적 분석 | Clang analyzer에서 경고 없음. CUDA 실행부는 분석하지 못함 |
| mock 서버 교차 빌드 | Android x86_64 대상으로 링크 성공. 실행하지 않음 |
| Linux 네이티브 빌드와 실제 TCP 테스트 | 미수행. Linux 실행 환경이 없고 로컬 TCP 연결도 WinError 10013으로 차단됨 |
| 실제 CUDA 서버 빌드·vecadd·GPU에서 두 클라이언트 | 미수행. Toolkit과 접근 가능한 NVIDIA 드라이버가 없음 |

Android 교차 빌드 결과물은 Linux glibc용 배포 바이너리가 아니다. 소스의 빌드 가능성을 일부 확인한 결과다. 실제 CUDA 헤더·라이브러리와의 빌드, 하드웨어 실행, 성능과 드라이버 오류 경로는 GPU 호스트에서 확인해야 한다.

인증·암호화, 사용자 stream·event, Async Runtime API, Unified Memory, device 전역 변수, 별도 컴파일과 Runtime API 전체 지원은 이번 범위에 포함하지 않는다. 네트워크에 신뢰할 수 없는 클라이언트를 직접 노출하는 용도로 설계하지 않았다.

클라이언트의 기존 `cudaDeviceReset`은 동기화 호출로만 동작한다. 실제 context 초기화 의미로 확장하지 않았다.

## 참고

- [NVIDIA Context Management](https://docs.nvidia.com/cuda/cuda-driver-api/cuda_driver_api/group__CUDA__CTX.html)
- [NVIDIA Execution Control](https://docs.nvidia.com/cuda/cuda-driver-api/cuda_driver_api/group__CUDA__EXEC.html)
