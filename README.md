# RemoteCU

GPU가 없는 Linux 클라이언트의 CUDA 호출을 LD_PRELOAD로 가로채 TCP로 서버 GPU에서 실행하는 프로젝트다. 테스트 앱은 `nvcc -cudart shared`로 동적 링크한다. 커널 코드는 REGISTER_FATBIN으로 전달한다.

## 현재 구현

클라이언트의 기존 호출과 wire 형식을 유지하면서 C 파트 서버를 접속·세션·검증·GPU·자원·FIFO 스케줄러로 나눴다. 스케줄러는 C 파트에 포함된다.

| 경로 | 역할 |
| --- | --- |
| `protocol.h` | 기존 opcode와 wire 구조체 |
| `common/io.h` | 부분 송수신·EINTR·EOF 처리 |
| `client/*.c`, `client/*.h` | CUDA 호출 가로채기 (`libremotecuda.so`). 파일 구성은 `client/internal.h` 참고 |
| `server/main.c`, `config.h` | 서버 시작·종료와 제한값 |
| `server/connection.*`, `session.*` | 접속, 스레드, 세션 수명 |
| `server/dispatch.*` | 요청 검증, 처리, 응답 |
| `server/gpu.*` | 세션별 Driver context·stream과 GPU 실행 |
| `server/resource.*`, `scheduler.*` | 소유권·할당량·회수와 비선점 FIFO |
| `tests/server/` | CPU 단위·mock·TCP 검증 |
| `tests/vecadd.cu` | 기존 CUDA 벡터 덧셈 앱 |
| `docs/server-design.md` | 설계, 잠금, 제한, 검증 결과 |

지원 범위는 기존 malloc/free, H2D·D2H·D2D 복사, memset, 동기화, fatbin·함수 등록과 커널 실행 경로다. `cuda`로 시작하는 Runtime API 전체 지원은 향후 목표이며 이번 구현에 포함하지 않는다.

## 빌드와 실행

서버는 Linux x86_64, CUDA Toolkit 12.4 이상과 호환 NVIDIA 드라이버가 필요하다. Driver API로 실행하며 libcudart를 링크하지 않는다. 클라이언트 공유 라이브러리는 CUDA 헤더 없이 빌드할 수 있다.

```sh
make client
make server CUDA_HOME=/usr/local/cuda
make example ARCH=sm_86
./rcuda-server 9999
```

다른 터미널 또는 GPU 없는 클라이언트에서 실행한다.

```sh
RCUDA_SERVER=<서버IP>:9999 LD_PRELOAD=./libremotecuda.so ./vecadd
```

`ARCH`는 서버 GPU에 맞춘다. CUDA 앱의 `-cudart shared` 옵션은 유지해야 한다. 기존 CUDA 12.8 이상 launch stub 경로도 유지했다.

## GPU 없이 테스트

Linux에서 다음 명령을 실행한다. 테스트에는 CUDA Toolkit이 필요하지 않다.

```sh
make test
make test-network
```

첫 명령은 자원·FIFO·요청 검증·단편화된 I/O·연결 정리·GPU 완료 대기를 검사한다. 두 번째는 CPU mock 서버에 실제 TCP로 연결하고 클라이언트 라이브러리와 두 프로세스를 검사한다. mock의 벡터 덧셈은 실제 GPU의 `vecadd.cu` 실행과 구분한다.

Windows CPU 보조 테스트는 아래와 같다. Clang·ld.lld와 MinGW C 헤더가 필요하며, Windows 테스트 어댑터를 사용한다.

```powershell
python tests/server/test_windows.py --clang-bin "Clang 실행 파일 디렉터리"
```

## 실행 정책과 제한

- 세션마다 Driver context와 stream 하나를 사용한다. GPU 요청은 명시적 FIFO로 직렬 실행하며 stream 완료 뒤에 다음 작업을 허용한다.
- 기본값은 최대 16개 세션, 요청·응답 각각 64 MiB, 세션의 추적된 GPU 메모리 256 MiB다. 상세 제한은 `server/config.h`에 있다.
- 복사·memset은 할당 내부 포인터와 범위를 검사한다. free는 시작 주소만 허용한다. 정상·비정상 종료에서는 남은 자원을 정리한다.
- FIFO는 비선점 정책이다. 긴 커널의 강제 중단이나 시간 공정성을 보장하지 않는다.
- 인증·암호화, 임의 GPU 코드의 완전한 보안 격리, 사용자 stream·event·Async Runtime API·Unified Memory는 지원하지 않는다.

## 이번에 확인한 결과

Windows 동기화 어댑터와 I/O·GPU mock을 사용한 CPU 테스트 3종은 PASS다. Clang 19로 Android x86_64 대상의 클라이언트 공유 라이브러리와 mock 서버 교차 빌드, 서버 core·테스트의 엄격한 구문 검사를 완료했다. 이 결과물은 Linux glibc 배포 바이너리가 아니다.

Linux 네이티브 빌드와 실제 TCP 테스트는 실행하지 못했다. 현재 실행 환경은 로컬 TCP 연결도 WinError 10013으로 차단한다. 실제 CUDA 서버 빌드, 기존 vecadd 원격 실행, GPU에서 두 클라이언트 실행은 Toolkit·드라이버가 있는 호스트에서 확인해야 한다.

제공받은 압축 파일 기준의 구현이며 GitHub 원격 최신 상태와 비교하지 못했다. 설계와 재현 절차, 검증 범위는 [서버 설계 문서](docs/server-design.md)에 정리했다.
