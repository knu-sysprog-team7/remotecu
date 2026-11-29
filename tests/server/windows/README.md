# Windows CPU 테스트 어댑터

이 파일들은 `test_windows.py` 전용이다. 운영 서버와 Linux 테스트에는 포함하지 않는다.

pthread의 테스트에 필요한 일부 연산을 Windows SRW lock, condition variable, thread, TLS로 연결한다. 시각은 QueryPerformanceCounter를 사용한다. 네트워크·파일 관련 헤더는 `rc_connection_serve` 본문의 컴파일에 필요한 선언만 제공하며, 실제 소켓을 구현하지 않는다. 송수신은 `mock_io.c`가 담당한다.

보조 스크립트는 MSVCRT·Kernel32의 import library를 로컬에서 생성한다. 운영 서버의 POSIX accept 루프, 실제 pthread 라이브러리, CUDA ABI, Linux 실행 파일을 검증하지 않는다. 재현에는 Windows 64비트, Clang·ld.lld, MinGW C 헤더가 필요하다. Android NDK에 포함된 Clang도 사용할 수 있다.
