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

## 통합본 검증 범위

Linux CPU 모의 서버에서 자원, FIFO, 프로토콜, TCP 클라이언트 테스트를 통과했다.
모니터의 세션 통계·요청 수 응답과 서버 이력 화면도 확인했다.
실제 CUDA 실행과 GPU 성능 수치는 CUDA Toolkit과 드라이버가 설치된 호스트에서 확인한다.

팀장 브랜치 압축 파일을 기준으로 통합했다. CUDA 요청과 기존 모니터 메시지의 형식을
유지했고, 요청 수와 FIFO 순서를 읽는 `OP_MONITOR_DETAIL`을 모니터 포트에 추가했다.
공용 `protocol.h` 변경은 팀 리뷰 대상이다.

## D 파트 통합 TUI 실행

기존 프로젝트와 별도로 압축을 풀고, 새 폴더의 최상위 `Makefile`이 있는 위치에서
아래 명령을 실행한다. 모든 화면은 C와 ncurses로 구현되어 있다.

TUI만 빌드하려면 `make top tui`를 실행한다. 256색 터미널에서는 차콜·회색과
호박색을 사용한다. `NO_COLOR=1`로 실행하면 터미널 기본색과 글자 강조를 사용한다.

```sh
make client server example top tui benchmark bench/delay_summary
```

같은 GPU 서버에 터미널을 세 개 열고, 모두 위 폴더에서 실행한다.
서버를 이미 켜둔 상태라면 포트가 겹치지 않도록 기존 개발용 서버를 먼저 종료한다.

**터미널 1 · GPU 서버**

```sh
RCUDA_MONITOR_SOCK="$PWD/monitor.sock" ./rcuda-server 9999 --monitor 9998
```

`9999`는 CUDA 요청 포트, `9998`은 같은 머신에서 접속하는 모니터 포트다.
서버 이력은 기본적으로 시작 폴더의 `rcuda-server.log`에 추가된다.
다른 경로를 쓰려면 서버와 서버 TUI 양쪽에 같은 `RCUDA_SERVER_LOG` 절대 경로를 전달한다.

**터미널 2 · 서버 화면**

```sh
./rcuda-top server 127.0.0.1:9998
```

실시간 세션과 연결 PID, 요청 수, 할당 메모리, FIFO 순서, 평균 대기·실행 시간을
볼 수 있다. `h` 키로 접속·완료·종료 이력(KST, 초 단위)을 열고 방향키로 탐색한다.
기존 테두리형 서버 화면은 `./tui/server-tui "$PWD/monitor.sock"`으로 연다.

**터미널 3 · 클라이언트 화면**

```sh
./rcuda-top client "/tmp/rcuda-top-$(id -u).sock"
```

`a`는 앱 선택, `b`는 벤치마크 결과, `Space`는 일시정지,
`s/f`는 갱신 속도, `c`는 화면 데이터 초기화, `q`는 종료다.
다른 터미널에서 다음 데모를 실행하면 클라이언트 화면에서 모니터링할 수 있다.

```sh
RCUDA_MONITOR="/tmp/rcuda-top-$(id -u).sock" \
RCUDA_METRICS=1 RCUDA_SERVER=127.0.0.1:9999 \
LD_PRELOAD="$PWD/libremotecuda.so" ./vecadd 8M
```

진행 중인 호출은 위 데모처럼 `RCUDA_METRICS=1`로 상태 파일을 켰을 때 보인다.
호출이 화면 갱신보다 짧으면 완료 기록에서 확인할 수 있다. 종료 후의 상태를
고정된 파일로 확인하거나 기존 카드형 클라이언트 화면을 쓰려면, 데모 실행 시
`RCUDA_CLIENT_STATUS="$PWD/client-demo.status"`도 환경변수로 넘긴 뒤
`./tui/client-tui "$PWD/client-demo.status"`를 실행한다.
이 파일을 통합 클라이언트 화면에서 읽으려면 화면 실행 시에도 같은
`RCUDA_CLIENT_STATUS`를 전달한다.

**검증과 성능 측정**

```sh
RCUDA_METRICS=0 RCUDA_SERVER=127.0.0.1:9999 \
  ./bench/compare --runs 5 --csv bench/direct.csv ./vecadd 8M
```

이후 통합 클라이언트 화면에서 `b`를 누르면 PASS/FAIL, 로컬/원격 중앙값,
오버헤드를 볼 수 있다. 로그 파일 기록 비용을 측정에 포함하지 않도록
클라이언트 실시간 상태 기록은 위 명령에서 끈다.

지연을 넣을 때는 다른 터미널에서 `./bench/delay_proxy 19000 9999 0`을
실행하고, 위 비교 명령의 `RCUDA_SERVER`를 `127.0.0.1:19000`으로,
CSV 경로를 `bench/proxy-0us.csv`로 바꾼다. 프록시를 종료한 뒤 동일한 방식으로
100, 1000 µs와 각 CSV 경로를 적용한다. 세 조건을 모은 뒤
`./bench/delay_summary`로 TOTAL과 LAUNCH 결과를 본다. 이 프록시는
루프백에서 요청 전달 전에 지연을 추가한다. 서버의 sudo 권한이 필요 없다.

### 테두리형 서버 TUI의 GPU 지표

`./tui/server-tui "$PWD/monitor.sock"`에서 기존 카드와 이력 화면을 사용하면서
세션 PID, 요청·작업 수, 메모리 사용량/한도, 할당 수와 평균 대기·실행 시간을 볼 수 있다.
전체 열을 보려면 터미널을 110칸 이상으로 넓힌다. 종료된 세션은 약 5초 동안
`CLOSED`로 남으며, 이 상태의 메모리와 할당 수는 세션의 최댓값이다.

`GPU %`는 화면 갱신 사이에 해당 세션이 GPU 스케줄러의 실행 슬롯을 사용한 시간의
비율이다. 테두리형 화면은 현재 실행 중인 작업의 경과 시간도 포함한다.
첫 표본, 새 세션의 첫 화면, 종료된 세션은 `-`로 표시한다.
이 지표는 RemoteCUDA 서버의 작업 시간을 나타낸다. NVIDIA 장치의 하드웨어 사용률은
별도로 측정되는 지표다. 기존 서버와 연결할 경우, 새 지표를 보려면 서버 바이너리도
다시 빌드하고 재시작한다. TCP/CUDA 메시지 형식은 이 업데이트에서 그대로 사용한다.

### 테두리형 클라이언트 TUI 화면 전환

`./tui/client-tui "$PWD/client-demo.status"`로 열면 LIVE 화면에서 요청 수와
송수신량, 서버 주소·PID, 현재 또는 마지막 CUDA 호출 결과를 확인할 수 있다.
`b` 키로 BENCHMARK 화면을 열어 최근 결과를 보고, 다시 `b`로 돌아온다.
`./tui/client-tui --bench`로 벤치마크 화면을 바로 열 수도 있다.
두 화면에 공통으로 쓰는 패널과 색상은 `tui/panels.h`에 있다.

### 서버 주소와 호출별 통계

테두리형 서버 TUI의 LIVE 화면은 실제로 설정된 TCP 모니터 주소와 CUDA 작업
포트, 새로고침 간격을 표시한다. TCP 모니터를 설정하지 않았다면 Local socket으로
표시한다. GPU MEM은 세션의 사용량/한도(MiB)와 한도 대비 비율이다.
옆의 GPU %는 스케줄러 실행 시간 비율이다.

카드형 클라이언트 TUI에서 `d`로 CALLS 화면을 연다. 위쪽에는 호출 종류별
완료 횟수·누적 왕복 시간·복사량이 표시된다. 아래쪽에는 최근 32건까지
요청 시각(KST, 밀리초), 호출 또는 커널 이름, 복사량 또는 커널 실행 구성,
왕복 시간이 표시된다. 복사량은 H2D/D2H 실제 데이터 바이트다.
LIVE의 송수신량은 프로토콜 헤더를 포함한다. 짧은 화면에서는 위/아래로
집계 표를, 왼쪽/오른쪽으로 최근 기록을 탐색한다.

두 LIVE 화면에서 Space로 일시정지하고, s/f로 갱신 간격을 조정한다.
클라이언트에서 c를 누르면 그 시점 이후 호출만 CALLS 화면에 집계된다.
새 통계를 기록하려면 `make client server tui`로 빌드한 뒤 최신 서버와
라이브러리를 실행한다. 예전 상태 파일도 LIVE에서 볼 수 있으며, CALLS
데이터는 새 라이브러리로 `RCUDA_METRICS=1`을 설정해 작업을 실행하면 생성된다.
