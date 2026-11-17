"""Linux TCP tests against the CPU mock. This does not run CUDA vecadd.cu."""
import ctypes as C
import os
from pathlib import Path
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]


def client(port, value):
    os.environ['RCUDA_SERVER'] = f'127.0.0.1:{port}'
    lib = C.CDLL(str(ROOT / 'libremotecuda.so'))
    lib.cudaMalloc.argtypes = [C.POINTER(C.c_void_p), C.c_size_t]
    lib.cudaMemcpy.argtypes = [C.c_void_p, C.c_void_p, C.c_size_t, C.c_int]
    lib.cudaMemset.argtypes = [C.c_void_p, C.c_int, C.c_size_t]
    lib.cudaFree.argtypes = [C.c_void_p]
    p = C.c_void_p()
    data = (C.c_ubyte * 32)(*[value] * 32)
    result = (C.c_ubyte * 32)()
    assert lib.cudaMalloc(C.byref(p), 32) == 0
    assert lib.cudaMemcpy(p, data, 32, 1) == 0
    assert lib.cudaMemcpy(result, p, 32, 2) == 0
    assert bytes(result) == bytes(data)
    assert lib.cudaMemset(p, value + 1, 32) == 0
    assert lib.cudaMemcpy(result, p, 32, 2) == 0
    assert bytes(result) == bytes([value + 1]) * 32
    assert lib.cudaFree(p) == 0
    print(f'client library {value}: PASS (CPU mock)')


def receive(s, n):
    out = bytearray()
    while len(out) < n:
        data = s.recv(n - len(out))
        if not data:
            raise EOFError('short response')
        out.extend(data)
    return bytes(out)


def call(s, op, payload=b''):
    packet = struct.pack('<IIQ', op, 0, len(payload)) + payload
    for i in range(0, len(packet), 3):
        s.sendall(packet[i:i + 3])
    status, reserved, n = struct.unpack('<iIQ', receive(s, 16))
    assert reserved == 0 and n <= 64 << 20
    return status, receive(s, n)


def raw_checks(port):
    def connect():
        s = socket.create_connection(('127.0.0.1', port), timeout=5)
        assert call(s, 1, struct.pack('<I', os.getpid())) == (0, b'')
        return s

    with connect() as a, connect() as b:
        status, data = call(a, 4, struct.pack('<Q', 32))
        assert status == 0
        ptr, = struct.unpack('<Q', data)
        assert call(b, 8, struct.pack('<Q', ptr))[0] == 1
        assert call(a, 5, struct.pack('<Q', ptr + 4) + b'abcd')[0] == 0
        assert call(a, 7, struct.pack('<QQ', ptr + 4, 4)) == (0, b'abcd')
        assert call(a, 7, struct.pack('<QQ', ptr + 30, 4))[0] == 1
        assert call(a, 7, struct.pack('<QQ', ptr, (64 << 20) + 1))[0] == 1
        assert call(a, 4, struct.pack('<Q', (256 << 20) + 1))[0] == 2
        assert call(a, 8, struct.pack('<Q', ptr + 1))[0] == 1
        assert call(a, 8, struct.pack('<Q', ptr))[0] == 0
        assert call(a, 8, struct.pack('<Q', ptr))[0] == 1

        fat = struct.pack('<IHHQ', 0xba55ed50, 1, 16, 1) + b'x'
        status, data = call(a, 2, fat)
        assert status == 0
        mid, = struct.unpack('<I', data)
        status, data = call(a, 3, struct.pack('<II', mid, 0) + b'vec_add\0')
        assert status == 0 and struct.unpack('<II4Q', data) == (4, 0, 8, 8, 8, 4)
        pointers = []
        for _ in range(3):
            status, data = call(a, 4, struct.pack('<Q', 16))
            assert status == 0
            pointers.append(struct.unpack('<Q', data)[0])
        values = struct.pack('<4f', 1, 2, 3, 4)
        for p in pointers[:2]:
            assert call(a, 5, struct.pack('<Q', p) + values)[0] == 0
        launch = struct.pack('<9I', 0, 1, 1, 1, 4, 1, 1, 0, 4)
        assert call(a, 6, launch + struct.pack('<3Qi', *pointers, 4))[0] == 0
        status, data = call(a, 7, struct.pack('<QQ', pointers[2], 16))
        assert status == 0 and struct.unpack('<4f', data) == (2, 4, 6, 8)
        # Leave these three allocations for EOF cleanup.
    with connect() as s:
        s.sendall(struct.pack('<IIQ', 2, 0, (64 << 20) + 1))
        assert struct.unpack('<iIQ', receive(s, 16))[0] == 1
        assert not s.recv(1)
    with connect() as s:
        assert call(s, 4, struct.pack('<Q', 32))[0] == 0
        s.sendall(struct.pack('<IIQ', 5, 0, 16) + b'partial')
        s.shutdown(socket.SHUT_WR)
        assert not s.recv(1)
    print('TCP protocol, registration, mock vector sum, ownership, ranges, quota: PASS')


def main():
    with socket.socket() as probe:
        probe.bind(('127.0.0.1', 0))
        port = probe.getsockname()[1]
    with tempfile.TemporaryFile() as log:
        server = subprocess.Popen([str(ROOT / '.test-bin/rcuda-server-mock'), str(port)],
                                  stdout=log, stderr=log)
        try:
            for _ in range(100):
                if server.poll() is not None:
                    raise RuntimeError('mock server exited before listening')
                try:
                    with socket.create_connection(('127.0.0.1', port), timeout=.1):
                        break
                except OSError:
                    time.sleep(.02)
            else:
                raise TimeoutError('mock server startup')
            clients = []
            try:
                for value in (17, 91):
                    clients.append(subprocess.Popen([sys.executable, __file__, '--client',
                                                      str(port), str(value)]))
                for process in clients:
                    assert process.wait(timeout=20) == 0
            finally:
                for process in clients:
                    if process.poll() is None:
                        process.kill()
                        process.wait()
            raw_checks(port)
        finally:
            if server.poll() is None:
                server.send_signal(signal.SIGTERM)
            try:
                result = server.wait(timeout=10)
            except subprocess.TimeoutExpired:
                server.kill(); server.wait()
                raise
            log.seek(0)
            sys.stderr.write(log.read().decode(errors='replace'))
        assert result == 0
    print('test_network: PASS (CPU mock; no physical GPU)')


if __name__ == '__main__':
    if len(sys.argv) > 1 and sys.argv[1] == '--client':
        client(int(sys.argv[2]), int(sys.argv[3]))
    else:
        main()
