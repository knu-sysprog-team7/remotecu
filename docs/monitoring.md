# 모니터링 화면과 성능 측정 도구

RemoteCU에는 서버와 클라이언트의 상태를 보는 터미널 화면이 두 종류 있다. 모두 C와 ncurses로 구현했다.

| 화면 | 실행 파일 | 데이터를 받는 곳 |
| --- | --- | --- |
| 통합 화면 | `rcuda-top server`, `rcuda-top client` | 서버 모니터 포트(TCP), 클라이언트 datagram 소켓 |
| 테두리형 화면 | `tui/server-tui`, `tui/client-tui` | 서버 로컬 소켓(`RCUDA_MONITOR_SOCK`), 클라이언트 상태 파일(`RCUDA_CLIENT_STATUS`) |

256색 터미널에서는 차콜·회색과 호박색을 사용한다. `NO_COLOR=1`로 실행하면 터미널 기본색과 글자 강조를 사용한다.

## 빌드

```sh
make client server example top tui benchmark bench/delay_summary
```

화면만 빌드하려면 `make top tui`를 실행한다.

## 실행 예: 터미널 세 개

모든 명령은 저장소 최상위 폴더에서 실행한다. 같은 포트를 쓰는 다른 서버가 이미 떠 있으면 포트 번호를 바꾼다.

**터미널 1 · GPU 서버**

```sh
RCUDA_MONITOR_SOCK="$PWD/monitor.sock" ./rcuda-server 9999 --monitor 9998
```

`9999`는 CUDA 요청 포트, `9998`은 모니터 포트다. 모니터 포트는 같은 머신(127.0.0.1)에서만 접속할 수 있다.
서버 이력은 기본적으로 시작 폴더의 `rcuda-server.log`에 추가된다. 다른 경로를 쓰려면 서버와 서버 화면 양쪽에 같은 `RCUDA_SERVER_LOG` 절대 경로를 전달한다.

**터미널 2 · 서버 화면**

```sh
./rcuda-top server 127.0.0.1:9998
```

실시간 세션과 연결 PID, 요청 수, 할당 메모리, FIFO 순서, 평균 대기·실행 시간을 볼 수 있다. `h` 키로 접속·완료·종료 이력(KST, 초 단위)을 열고 방향키로 탐색한다.
테두리형 서버 화면은 `./tui/server-tui "$PWD/monitor.sock"`으로 연다.

**터미널 3 · 클라이언트 화면**

```sh
./rcuda-top client "/tmp/rcuda-top-$(id -u).sock"
```

`a`는 앱 선택, `b`는 벤치마크 결과, `Space`는 일시정지, `s`/`f`는 갱신 속도, `c`는 화면 데이터 초기화, `q`는 종료다.
다른 터미널에서 다음 데모를 실행하면 클라이언트 화면에 호출이 나타난다.

```sh
RCUDA_MONITOR="/tmp/rcuda-top-$(id -u).sock" \
RCUDA_METRICS=1 RCUDA_SERVER=127.0.0.1:9999 \
LD_PRELOAD="$PWD/libremotecuda.so" ./vecadd 8M
```

진행 중인 호출은 `RCUDA_METRICS=1`로 상태 기록을 켰을 때 보인다. 화면 갱신 주기보다 짧은 호출은 완료 기록에서 확인한다.
종료 후의 상태를 파일로 남기거나 테두리형 클라이언트 화면을 쓰려면, 데모 실행 시 `RCUDA_CLIENT_STATUS="$PWD/client-demo.status"`를 함께 넘긴 뒤 `./tui/client-tui "$PWD/client-demo.status"`를 실행한다. 이 파일을 통합 클라이언트 화면에서 읽으려면 화면 실행 시에도 같은 `RCUDA_CLIENT_STATUS`를 전달한다.

## 환경 변수

| 변수 | 쓰는 곳 | 의미 |
| --- | --- | --- |
| `RCUDA_SERVER` | 클라이언트 | 접속할 서버 `host:port` (기본 `127.0.0.1:9999`) |
| `RCUDA_MONITOR` | 클라이언트, `rcuda-top client` | 호출 기록을 보낼 datagram 소켓 경로 |
| `RCUDA_METRICS` | 클라이언트 | `1`이면 진행 중인 호출 상태를 기록 |
| `RCUDA_CLIENT_STATUS` | 클라이언트, 클라이언트 화면 | 상태 파일 경로 |
| `RCUDA_MONITOR_SOCK` | 서버, `tui/server-tui` | 테두리형 서버 화면용 로컬 소켓 경로 |
| `RCUDA_SERVER_LOG` | 서버, 서버 화면 | 서버 이력 파일 경로 |

## 테두리형 서버 화면의 지표

`./tui/server-tui "$PWD/monitor.sock"`은 세션 PID, 요청·작업 수, 메모리 사용량/한도, 할당 수와 평균 대기·실행 시간을 보여 준다. 전체 열을 보려면 터미널을 110칸 이상으로 넓힌다. 종료된 세션은 약 5초 동안 `CLOSED`로 남으며, 이때의 메모리와 할당 수는 그 세션의 최댓값이다.

`GPU %`는 화면 갱신 사이에 해당 세션이 GPU 스케줄러의 실행 슬롯을 사용한 시간의 비율이다. 현재 실행 중인 작업의 경과 시간도 포함한다. 첫 표본, 새 세션의 첫 화면, 종료된 세션은 `-`로 표시한다. 이 값은 RemoteCU 서버의 작업 시간이며, NVIDIA 장치의 하드웨어 사용률과는 다른 지표다.

LIVE 화면은 설정된 TCP 모니터 주소와 CUDA 요청 포트, 새로고침 간격을 표시한다. TCP 모니터를 설정하지 않았다면 Local socket으로 표시한다. GPU MEM은 세션의 사용량/한도(MiB)와 한도 대비 비율이다.

## 테두리형 클라이언트 화면

`./tui/client-tui "$PWD/client-demo.status"`로 열면 LIVE 화면에서 요청 수와 송수신량, 서버 주소·PID, 현재 또는 마지막 CUDA 호출 결과를 볼 수 있다.

- `b`: BENCHMARK 화면으로 전환하고, 다시 `b`로 돌아온다. `./tui/client-tui --bench`로 바로 열 수도 있다.
- `d`: CALLS 화면. 위쪽에는 호출 종류별 완료 횟수·누적 왕복 시간·복사량, 아래쪽에는 최근 32건의 요청 시각(KST, 밀리초), 호출 또는 커널 이름, 복사량 또는 커널 실행 구성, 왕복 시간이 표시된다. 복사량은 H2D/D2H 데이터 바이트이고, LIVE의 송수신량은 프로토콜 헤더를 포함한다. 짧은 화면에서는 위/아래로 집계 표를, 왼쪽/오른쪽으로 최근 기록을 탐색한다.
- `Space`로 일시정지하고 `s`/`f`로 갱신 간격을 조정한다. `c`를 누르면 그 시점 이후 호출만 CALLS 화면에 집계된다.

두 화면에 공통으로 쓰는 패널과 색상은 `tui/panels.h`에 있다.

## 성능 측정 도구

| 도구 | 용도 |
| --- | --- |
| `bench/compare` | 같은 앱을 로컬(GPU 직접)과 원격으로 번갈아 실행해 결과 일치 여부와 시간을 CSV로 남긴다 |
| `bench/delay_proxy` | 클라이언트와 서버 사이에서 요청마다 지연을 더하는 TCP 프록시 (sudo 불필요) |
| `bench/delay_summary` | 지연 조건별 CSV를 모아 TOTAL과 LAUNCH 결과를 표로 보여 준다 |

```sh
RCUDA_METRICS=0 RCUDA_SERVER=127.0.0.1:9999 \
  ./bench/compare --runs 5 --csv bench/direct.csv ./vecadd 8M
```

이후 통합 클라이언트 화면에서 `b`를 누르면 PASS/FAIL, 로컬/원격 중앙값, 오버헤드를 볼 수 있다. 상태 파일 기록 비용이 측정에 들어가지 않도록 위 명령에서는 `RCUDA_METRICS=0`으로 끈다.

지연을 넣으려면 다른 터미널에서 프록시를 띄우고, 비교 명령의 `RCUDA_SERVER`를 프록시 포트로 바꾼다.

```sh
./bench/delay_proxy 19000 9999 1000      # 19000번으로 받아 9999번 서버로, 요청마다 1000 µs 지연
RCUDA_METRICS=0 RCUDA_SERVER=127.0.0.1:19000 \
  ./bench/compare --runs 5 --csv bench/proxy-1000us.csv ./vecadd 8M
```

지연 값마다 프록시를 다시 띄워 CSV를 모은 뒤 `./bench/delay_summary 0us.csv 100us.csv 1000us.csv` 형식으로 세 조건을 비교한다.
