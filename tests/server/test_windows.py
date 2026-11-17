from pathlib import Path
import subprocess
import sys
import argparse
import os

ROOT = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description='Win64 CPU tests with Windows test adapters, not a Linux/CUDA build.')
parser.add_argument('--clang-bin', type=Path)
options = parser.parse_args()
if sys.platform != 'win32':
    parser.error('On Linux, use make test.')
candidates = []
for local in (Path(os.environ.get('LOCALAPPDATA', '')), Path.home()/'AppData/Local'):
    candidates.extend(sorted((local/'Android/Sdk/ndk').glob('*/toolchains/llvm/prebuilt/windows-x86_64/bin')))
BIN = options.clang_bin or (candidates[-1] if candidates else None)
if BIN is None or not (BIN/'clang.exe').is_file() or not (BIN/'ld.lld.exe').is_file():
    parser.error('Supply --clang-bin with clang.exe and ld.lld.exe. MinGW C headers must also be installed.')
SHIMS = ROOT / 'tests/server/windows'
OUT = ROOT / '.test-bin/windows'
OUT.mkdir(parents=True, exist_ok=True)

def run(args):
    result = subprocess.run([str(x) for x in args], capture_output=True, text=True)
    if result.stdout:
        print(result.stdout, end='')
    if result.stderr:
        print(result.stderr, end='', file=sys.stderr)
    if result.returncode:
        raise SystemExit(result.returncode)

imports = {
 'msvcrt': 'puts malloc calloc free memcpy memset memmove memcmp strlen strcmp memchr snprintf printf fprintf fputs abort _errno _assert __iob_func strerror perror _iob',
 'kernel32': 'AcquireSRWLockExclusive ReleaseSRWLockExclusive SleepConditionVariableSRW WakeAllConditionVariable CreateThread WaitForSingleObject CloseHandle TlsAlloc TlsGetValue TlsSetValue QueryPerformanceCounter QueryPerformanceFrequency Sleep'
}
for dll, exports in imports.items():
    definition = OUT / f'{dll}.def'
    definition.write_text(f'LIBRARY {dll}.dll\nEXPORTS\n' + '\n'.join(x+' DATA' if x=='_iob' else x for x in exports.split()) + '\n')
    run([BIN/'ld.lld.exe', '-flavor', 'link', '/dll', '/noentry', '/machine:x64',
         f'/def:{definition}', f'/out:{OUT/(dll+"-imports.dll")}', f'/implib:{OUT/(dll+".lib")}'])

flags = ['-std=c11', '-Wall', '-Wextra', '-Werror', '-D__USE_MINGW_ANSI_STDIO=0',
         '-DECONNRESET=104', '-DEWOULDBLOCK=EAGAIN', '-ffunction-sections', '-fdata-sections', '-I'+str(SHIMS), '-I'+str(ROOT/'server')]

def compile(path, name, extra=()):
    obj = OUT / (name+'.obj')
    run([BIN/'clang.exe', *flags, *extra, '-c', path, '-o', obj])
    return obj

support = compile(SHIMS/'win_support.c', 'win_support')
common = {}
for name in ('resource','scheduler','session','dispatch','connection'):
    source = ROOT/f'server/{name}.c'
    if name == 'connection':
        text = source.read_text(encoding='utf-8').split('static void *worker_main')[0]
        text = text.replace('../common/io.h', (ROOT/'common/io.h').as_posix())
        source = OUT/'connection_serve.c'
        source.write_text(text, encoding='utf-8')
    common[name] = compile(source, name,
                           ['-Dsend=rc_test_send', '-Drecv=rc_test_recv'])
mock = [compile(ROOT/f'tests/server/{name}.c', name) for name in ('mock_gpu', 'mock_io')]
for test, names, extras in [
 ('test_resource', ['resource'], []),
 ('test_scheduler', ['scheduler'], []),
 ('test_protocol', list(common), mock),
]:
    obj = compile(ROOT/f'tests/server/{test}.c', test,
                  ['-Dsend=rc_test_send', '-Drecv=rc_test_recv'])
    executable = OUT/(test+'.exe')
    run([BIN/'ld.lld.exe', '-flavor','link','/entry:main','/subsystem:console','/opt:ref',
         '/out:'+str(executable), obj, *[common[n] for n in names], *extras, support,
         OUT/'msvcrt.lib', OUT/'kernel32.lib'])
    run([executable])

print('Win64 CPU tests: Windows mutex/condition/time adapters and mock I/O. No POSIX accept loop or CUDA execution.')
