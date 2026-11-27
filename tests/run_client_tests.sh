#!/usr/bin/env bash
# run_client_tests.sh — client(libremotecuda.so) 검증 앱을 빌드하고 실행한다.
#
# 사용법:  RCUDA_SERVER=host:port tests/run_client_tests.sh
#   - 이 스크립트는 서버를 직접 띄우지 않는다. 먼저 실행 중인 rcuda-server 주소를 지정한다.
#   - 이 컴퓨터에 GPU가 있으면 같은 앱을 로컬(가로채기 없이)로도 실행해 결과를 비교한다.
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
CUDA_HOME=${CUDA_HOME:-/usr/local/cuda}
NVCC=${NVCC:-$CUDA_HOME/bin/nvcc}
ARCH=${ARCH:-sm_86}
OUT=$ROOT/.test-bin
APPS="vecadd client_memory client_kernels client_threads"

if [ -z "${RCUDA_SERVER:-}" ]; then
    echo "RCUDA_SERVER를 지정하세요. 예: RCUDA_SERVER=127.0.0.1:9999 $0" >&2
    exit 2
fi

make -C "$ROOT" --no-print-directory client >/dev/null || exit 1
mkdir -p "$OUT"
for app in $APPS; do
    # 가로챌 수 있도록 반드시 -cudart shared 로 빌드한다
    "$NVCC" -cudart shared -arch="$ARCH" -I"$ROOT/tests" -o "$OUT/$app" "$ROOT/tests/$app.cu" || exit 1
done

has_gpu=0
command -v nvidia-smi >/dev/null 2>&1 && nvidia-smi -L >/dev/null 2>&1 && has_gpu=1

fail=0
run() {   # run <이름> <명령...>
    local name=$1; shift
    local log=$OUT/$name.out
    if timeout 120 "$@" >"$log" 2>&1; then
        echo "PASS  $name"
    else
        echo "FAIL  $name"; sed 's/^/      /' "$log" | grep -v '^      ok' | tail -20; fail=1
    fi
}
for app in $APPS; do
    [ $has_gpu = 1 ] && run "$app (로컬)" "$OUT/$app"
    run "$app (원격 $RCUDA_SERVER)" env LD_PRELOAD="$ROOT/libremotecuda.so" "$OUT/$app"
done
exit $fail
