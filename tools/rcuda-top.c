/* rcuda-top.c — RemoteCU 모니터 (클라이언트 화면)
 *
 * 사용법:
 *   rcuda-top client [소켓 경로]          (기본: $RCUDA_MONITOR, 없으면 /tmp/rcuda-top.sock)
 *   RCUDA_MONITOR=<같은 경로> LD_PRELOAD=./libremotecuda.so ./vecadd
 *
 * libremotecuda.so가 서버 요청마다 보내는 기록(common/monitor.h)을 UNIX datagram 소켓으로 받아
 * 호출 종류별 누적과 최근 호출 목록을 curses 화면에 보여 준다.
 *
 * 이벤트 처리 구조 (7장 이벤트 기반 프로그래밍):
 *   SIGALRM  setitimer 간격 타이머      → tick  : 화면 다시 그리기
 *   SIGIO    키보드·기록 소켓(O_ASYNC)   → input : 키 처리, 기록 읽기
 *   SIGUSR1  다른 프로세스의 kill()      → tick  : 즉시 갱신, 보낸 pid 표시
 *   SIGINT, SIGTERM                     → done  : 터미널 복구 후 종료
 * 핸들러는 플래그만 세운다. curses 함수는 시그널 핸들러에서 안전하게 부를 수 없기 때문이다
 * (man 7 signal-safety). 실제 일은 메인 루프가 시그널을 막은 상태(임계 영역)에서 하고,
 * sigsuspend()로 차단 해제와 대기를 한 번에 한다.
 *
 * 키: space 일시정지  s 느리게  f 빠르게  a 앱 선택  c 지우기  q 종료
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <curses.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "../common/monitor.h"
#include "../protocol.h"

#define MAX_APPS    32
#define MAX_NAMES   512
#define RECENT      256
#define NOPS        (OP_SYNC + 1)
#define MIN_TICK_MS 100
#define MAX_TICK_MS 5000

/* ---- 모은 데이터 ---- */

typedef struct { uint64_t count, ns, bytes, errors; } op_stat;
typedef struct {
    uint32_t pid;
    int exited;          /* BYE 기록을 받았거나 kill(pid, 0)이 ESRCH */
    char comm[16];       /* /proc/<pid>/comm */
    op_stat ops[NOPS];
} app_t;
typedef struct { uint32_t pid, id; char name[88]; } kname_t;

static app_t apps[MAX_APPS];
static int napps;
static kname_t knames[MAX_NAMES];   /* (pid, func_id) → 커널 이름. REGISTER_FUNC 기록에서 얻는다 */
static int nknames;
static rc_monitor_rec recent[RECENT]; /* 최근 기록 원형 버퍼 */
static unsigned long nrecent;         /* 지금까지 받은 기록 수 (버퍼 위치 = nrecent % RECENT) */
static unsigned long ndropped;        /* 크기가 맞지 않아 버린 datagram */

/* ---- 화면 상태 ---- */

static int sel = -1;                  /* -1: 모든 앱, 그 외: apps[] 번호 */
static int paused;
static int tick_ms = 500;

/* ---- 시그널 플래그 (핸들러 ↔ 메인 루프) ---- */

static volatile sig_atomic_t tick = 1, input = 1, done;
static volatile sig_atomic_t usr1_pid;

static void on_alarm(int s) { (void)s; tick = 1; }
static void on_io(int s) { (void)s; input = 1; }
static void on_stop(int s) { (void)s; done = 1; }
static void on_usr1(int s, siginfo_t* si, void* ctx) {   /* SA_SIGINFO: 보낸 프로세스를 안다 */
    (void)s; (void)ctx;
    usr1_pid = si->si_pid;
    tick = 1;
}

/* ---- 보조 함수 ---- */

static const char* op_label(uint32_t op) {
    switch (op) {
    case OP_HELLO:           return "connect (HELLO)";
    case OP_REGISTER_FATBIN: return "register fatbin";
    case OP_REGISTER_FUNC:   return "register kernel";
    case OP_MALLOC:          return "cudaMalloc";
    case OP_MEMCPY_H2D:      return "cudaMemcpy H2D";
    case OP_LAUNCH:          return "kernel launch";
    case OP_MEMCPY_D2H:      return "cudaMemcpy D2H";
    case OP_FREE:            return "cudaFree";
    case OP_BYE:             return "exit (BYE)";
    case OP_MEMCPY_D2D:      return "cudaMemcpy D2D";
    case OP_MEMSET:          return "cudaMemset";
    case OP_SYNC:            return "cudaDeviceSynchronize";
    default:                 return "?";
    }
}

static void fmt_bytes(char* out, size_t cap, uint64_t b) {
    if (!b)                 snprintf(out, cap, "-");
    else if (b < 1024)      snprintf(out, cap, "%llu B", (unsigned long long)b);
    else if (b < 1ULL << 20) snprintf(out, cap, "%.1f KB", b / 1024.0);
    else if (b < 1ULL << 30) snprintf(out, cap, "%.1f MB", b / 1048576.0);
    else                    snprintf(out, cap, "%.2f GB", b / 1073741824.0);
}

static void fmt_time(char* out, size_t cap, uint64_t ns) {
    if (ns < 1000000ULL)          snprintf(out, cap, "%.0f us", ns / 1e3);
    else if (ns < 1000000000ULL)  snprintf(out, cap, "%.2f ms", ns / 1e6);
    else                          snprintf(out, cap, "%.2f s", ns / 1e9);
}

/* "_Z14kernel_vec_addPfPKfS1_i" → "kernel_vec_add". 네임스페이스 등 다른 형식은 그대로 둔다. */
static void short_name(char* out, size_t cap, const char* mangled) {
    const char* p = mangled;
    if (p[0] == '_' && p[1] == 'Z' && isdigit((unsigned char)p[2])) {
        char* end;
        long n = strtol(p + 2, &end, 10);
        if (n > 0 && (size_t)n < cap && (long)strlen(end) >= n) {
            memcpy(out, end, (size_t)n);
            out[n] = '\0';
            return;
        }
    }
    snprintf(out, cap, "%s", mangled);
}

static const char* kernel_name(uint32_t pid, uint32_t id) {
    for (int i = 0; i < nknames; i++)
        if (knames[i].pid == pid && knames[i].id == id) return knames[i].name;
    return NULL;
}

static app_t* find_app(uint32_t pid) {
    for (int i = 0; i < napps; i++)
        if (apps[i].pid == pid) return &apps[i];
    int slot = napps < MAX_APPS ? napps++ : -1;
    if (slot < 0) {                      /* 가득 차면 끝난 앱 자리를 재사용 */
        for (int i = 0; i < napps; i++)
            if (apps[i].exited) { slot = i; break; }
        if (slot < 0) return NULL;
    }
    app_t* a = &apps[slot];
    memset(a, 0, sizeof *a);
    a->pid = pid;
    char path[64];
    snprintf(path, sizeof path, "/proc/%u/comm", pid);
    FILE* f = fopen(path, "r");
    if (f) {
        if (fgets(a->comm, sizeof a->comm, f)) a->comm[strcspn(a->comm, "\n")] = '\0';
        fclose(f);
    }
    if (!a->comm[0]) snprintf(a->comm, sizeof a->comm, "?");
    return a;
}

/* ---- 기록 받기 ---- */

static void add_record(const rc_monitor_rec* r) {
    app_t* a = find_app(r->pid);
    if (!a) return;
    if (r->op < NOPS) {
        op_stat* s = &a->ops[r->op];
        s->count++;
        s->ns += r->dur_ns;
        s->bytes += r->bytes;
        if (r->status) s->errors++;
    }
    if (r->op == OP_BYE) a->exited = 1;
    if (r->op == OP_REGISTER_FUNC && nknames < MAX_NAMES) {
        kname_t* k = &knames[nknames++];
        k->pid = r->pid;
        k->id = r->func_id;
        memcpy(k->name, r->name, sizeof k->name);
        k->name[sizeof k->name - 1] = '\0';
    }
    recent[nrecent++ % RECENT] = *r;
}

/* 소켓에 쌓인 기록을 모두 읽는다. SIGIO는 몇 개가 도착했는지 알려 주지 않으므로 EAGAIN까지 읽는다. */
static void drain_records(int fd) {
    rc_monitor_rec r;
    for (;;) {
        ssize_t n = recv(fd, &r, sizeof r, MSG_TRUNC);   /* MSG_TRUNC: 실제 datagram 크기를 돌려받는다 */
        if (n < 0) {
            if (errno == EINTR) continue;
            break;                                       /* EAGAIN: 다 읽었다 */
        }
        if ((size_t)n != sizeof r) { ndropped++; continue; }
        r.name[sizeof r.name - 1] = '\0';
        add_record(&r);
    }
}

/* 끝났는데 BYE를 못 보낸 앱(비정상 종료)을 찾는다. kill(pid, 0)은 시그널 없이 존재만 확인한다. */
static void check_alive(void) {
    for (int i = 0; i < napps; i++)
        if (!apps[i].exited && kill((pid_t)apps[i].pid, 0) == -1 && errno == ESRCH) apps[i].exited = 1;
}

/* ---- 간격 타이머 (강의 set_ticker.c와 같은 방식) ---- */

static void set_ticker(int ms) {
    struct itimerval t;
    t.it_value.tv_sec = ms / 1000;              /* 첫 알람까지 */
    t.it_value.tv_usec = (ms % 1000) * 1000;
    t.it_interval = t.it_value;                 /* 그 뒤 반복 간격 */
    setitimer(ITIMER_REAL, &t, NULL);
}

/* ---- 화면 ---- */

static void sum_selected(op_stat out[NOPS]) {
    memset(out, 0, sizeof(op_stat) * NOPS);
    for (int i = 0; i < napps; i++) {
        if (sel >= 0 && i != sel) continue;
        for (int op = 0; op < NOPS; op++) {
            out[op].count += apps[i].ops[op].count;
            out[op].ns += apps[i].ops[op].ns;
            out[op].bytes += apps[i].ops[op].bytes;
            out[op].errors += apps[i].ops[op].errors;
        }
    }
}

/* (y, x)부터 한 줄을 쓰되 화면 오른쪽 끝에서 자른다. 줄이 넘쳐 다음 행을 덮지 않게 한다. */
static void put(int y, int x, int attr, const char* fmt, ...) __attribute__((format(printf, 4, 5)));
static void put(int y, int x, int attr, const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (y < 0 || y >= LINES || x >= COLS) return;
    attron(attr);
    mvaddnstr(y, x, buf, COLS - x);
    attroff(attr);
}

static void draw(const char* path) {
    char b1[32], b2[32], b3[32];
    erase();

    /* 0행: 제목 줄. 경로가 길면 끝부분만 보여 준다 */
    size_t plen = strlen(path);
    const char* shown = plen > 40 ? path + plen - 37 : path;
    mvhline(0, 0, ' ' | A_REVERSE, COLS);
    put(0, 1, A_REVERSE, "RemoteCU client monitor   socket %s%s   refresh %d ms%s", plen > 40 ? "..." : "",
        shown, tick_ms, paused ? "   [PAUSED]" : "");

    /* 1행: 앱 목록 (선택된 항목 강조) */
    int x = 1;
    put(1, x, 0, "apps: ");
    x += 6;
    put(1, x, sel < 0 ? A_REVERSE : 0, "[all]");
    x += 5;
    for (int i = 0; i < napps && x < COLS; i++) {
        char item[64];
        int n = snprintf(item, sizeof item, "%u %s (%s)", apps[i].pid, apps[i].comm,
                         apps[i].exited ? "exited" : "running");
        put(1, x + 2, sel == i ? A_REVERSE : 0, "%s", item);
        x += 2 + n;
    }
    if (!napps) put(1, x, A_DIM, "  waiting for apps run with %s=<socket path>", RC_MONITOR_ENV);

    /* 3행부터: 호출 종류별 누적 */
    op_stat st[NOPS], total = {0, 0, 0, 0};
    sum_selected(st);
    int y = 3;
    put(y++, 1, A_BOLD, "%-24s %7s %12s %12s %11s %6s", "CALL", "COUNT", "TOTAL TIME", "AVG TIME", "BYTES",
        "ERRORS");
    for (int op = 0; op < NOPS && y < LINES - 4; op++) {
        if (!st[op].count) continue;
        fmt_time(b1, sizeof b1, st[op].ns);
        fmt_time(b2, sizeof b2, st[op].ns / st[op].count);
        fmt_bytes(b3, sizeof b3, st[op].bytes);
        put(y++, 1, 0, "%-24s %7llu %12s %12s %11s %6llu", op_label((uint32_t)op),
            (unsigned long long)st[op].count, b1, b2, b3, (unsigned long long)st[op].errors);
        total.count += st[op].count;
        total.ns += st[op].ns;
        total.bytes += st[op].bytes;
        total.errors += st[op].errors;
    }
    fmt_time(b1, sizeof b1, total.ns);
    fmt_bytes(b3, sizeof b3, total.bytes);
    put(y++, 1, A_DIM, "%-24s %7llu %12s %12s %11s %6llu", "total", (unsigned long long)total.count, b1, "", b3,
        (unsigned long long)total.errors);

    /* 최근 호출: 새것부터 */
    y++;
    put(y++, 1, A_BOLD, "%-12s %7s  %-22s %-32s %10s %10s", "RECENT", "PID", "CALL", "DETAIL", "BYTES", "TIME");
    unsigned long have = nrecent < RECENT ? nrecent : RECENT;
    for (unsigned long k = 0; k < have && y < LINES - 1; k++) {
        const rc_monitor_rec* r = &recent[(nrecent - 1 - k) % RECENT];
        if (sel >= 0 && r->pid != apps[sel].pid) continue;
        time_t sec = (time_t)(r->start_ns / 1000000000ULL);
        struct tm tm;
        localtime_r(&sec, &tm);
        char when[16], detail[64] = "", kn[64];
        snprintf(when, sizeof when, "%02d:%02d:%02d.%03d", tm.tm_hour, tm.tm_min, tm.tm_sec,
                 (int)(r->start_ns / 1000000ULL % 1000));
        if (r->op == OP_REGISTER_FUNC) {
            short_name(kn, sizeof kn, r->name);
            snprintf(detail, sizeof detail, "%s", kn);
        } else if (r->op == OP_LAUNCH) {
            const char* name = kernel_name(r->pid, r->func_id);
            if (name) short_name(kn, sizeof kn, name);
            else snprintf(kn, sizeof kn, "func %u", r->func_id);
            snprintf(detail, sizeof detail, "%.40s %s", kn, r->name);
        }
        if (r->status) snprintf(detail + strlen(detail), sizeof detail - strlen(detail), "%serror %d",
                                detail[0] ? "  " : "", r->status);
        fmt_bytes(b1, sizeof b1, r->bytes);
        fmt_time(b2, sizeof b2, r->dur_ns);
        put(y++, 1, r->status ? A_BOLD : 0, "%-12s %7u  %-22s %-32.32s %10s %10s", when, r->pid,
            op_label(r->op), detail, b1, r->op == OP_BYE ? "-" : b2);
    }

    /* 마지막 행: 키 안내와 상태 */
    char extra[64] = "";
    if (usr1_pid) snprintf(extra, sizeof extra, "   SIGUSR1 from pid %d", (int)usr1_pid);
    if (ndropped) snprintf(extra + strlen(extra), sizeof extra - strlen(extra), "   dropped %lu", ndropped);
    mvhline(LINES - 1, 0, ' ' | A_REVERSE, COLS);
    put(LINES - 1, 1, A_REVERSE, "[space] pause  [s] slower  [f] faster  [a] app  [c] clear  [q] quit%s", extra);
    refresh();   /* 가상 화면을 실제 화면에 한 번에 반영 */
}

/* 키를 모두 처리한다. 화면을 바로 다시 그려야 하면 1. */
static int handle_keys(void) {
    int redraw = 0, c;
    while ((c = getch()) != ERR) {
        switch (c) {
        case ' ': paused = !paused; redraw = 1; break;
        case 's': if (tick_ms * 2 <= MAX_TICK_MS) { tick_ms *= 2; set_ticker(tick_ms); } redraw = 1; break;
        case 'f': if (tick_ms / 2 >= MIN_TICK_MS) { tick_ms /= 2; set_ticker(tick_ms); } redraw = 1; break;
        case 'a': case '\t': sel = sel + 1 < napps ? sel + 1 : -1; redraw = 1; break;
        case 'c':
            for (int i = 0; i < napps; i++) memset(apps[i].ops, 0, sizeof apps[i].ops);
            nrecent = 0; ndropped = 0; redraw = 1;
            break;
        case 'q': case 'Q': done = 1; break;
        case KEY_RESIZE: redraw = 1; break;
        }
    }
    return redraw;
}

/* ---- 준비와 정리 ---- */

/* 기록을 받을 소켓을 만든다. 다른 rcuda-top이 같은 경로를 쓰고 있으면 실패한다. */
static int open_socket(const char* path) {
    struct sockaddr_un addr;
    if (strlen(path) >= sizeof addr.sun_path) { fprintf(stderr, "socket path too long\n"); return -1; }
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, strlen(path) + 1);

    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) { perror("socket"); return -1; }
    mode_t old = umask(077);   /* 소켓 파일을 만든 사용자만 기록을 보낼 수 있게 (0600) */
    int rc = bind(fd, (struct sockaddr*)&addr, sizeof addr);
    if (rc < 0 && errno == EADDRINUSE) {
        /* 파일이 남아 있다. 받는 프로세스가 살아 있는지 connect로 확인한다. */
        int probe = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        int alive = probe >= 0 && connect(probe, (struct sockaddr*)&addr, sizeof addr) == 0;
        int refused = !alive && errno == ECONNREFUSED;
        if (probe >= 0) close(probe);
        if (alive) {
            fprintf(stderr, "another rcuda-top is already using %s\n", path);
        } else if (refused) {     /* 이전 실행이 남긴 파일: 지우고 다시 bind */
            unlink(path);
            rc = bind(fd, (struct sockaddr*)&addr, sizeof addr);
        }
    }
    umask(old);
    if (rc < 0) {
        if (errno != EADDRINUSE) perror("bind");
        close(fd);
        return -1;
    }
    int buf = 1 << 20;            /* 기록이 몰려도 덜 버리도록 수신 버퍼를 늘린다 */
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf);
    return fd;
}

/* fd에 입력이 오면 이 프로세스가 SIGIO를 받게 한다. 원래 플래그를 돌려준다. */
static int enable_async(int fd) {
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETOWN, getpid()) < 0 ||
        fcntl(fd, F_SETFL, flags | O_ASYNC | O_NONBLOCK) < 0)
        return -1;
    return flags;
}

static void install(int sig, void (*fn)(int), const sigset_t* mask) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = fn;
    sa.sa_mask = *mask;          /* 핸들러가 도는 동안 나머지 시그널을 막는다 */
    sa.sa_flags = SA_RESTART;    /* 시그널로 중단된 시스템 콜을 다시 시작 */
    sigaction(sig, &sa, NULL);
}

static int run_client(const char* path) {
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        fprintf(stderr, "rcuda-top needs a terminal\n");
        return 1;
    }
    int fd = open_socket(path);
    if (fd < 0) return 1;

    /* 시그널 집합: 핸들러의 sa_mask와 메인 루프의 임계 영역에 같이 쓴다 */
    sigset_t mask, old;
    sigemptyset(&mask);
    sigaddset(&mask, SIGALRM);
    sigaddset(&mask, SIGIO);
    sigaddset(&mask, SIGUSR1);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);

    /* initscr 전에 등록해야 curses가 SIGINT·SIGTERM을 자기 핸들러로 바꾸지 않는다 */
    install(SIGALRM, on_alarm, &mask);
    install(SIGIO, on_io, &mask);
    install(SIGINT, on_stop, &mask);
    install(SIGTERM, on_stop, &mask);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_usr1;
    sa.sa_mask = mask;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;   /* siginfo_t로 보낸 pid를 받는다 */
    sigaction(SIGUSR1, &sa, NULL);

    sigprocmask(SIG_BLOCK, &mask, &old);     /* 준비가 끝날 때까지 시그널을 미룬다 */

    initscr();
    cbreak();
    noecho();
    curs_set(0);
    keypad(stdscr, TRUE);
    nodelay(stdscr, TRUE);

    int stdin_flags = enable_async(STDIN_FILENO);
    if (stdin_flags < 0 || enable_async(fd) < 0) {
        endwin();
        perror("fcntl O_ASYNC");
        if (stdin_flags >= 0) fcntl(STDIN_FILENO, F_SETFL, stdin_flags);
        close(fd);
        unlink(path);
        return 1;
    }
    set_ticker(tick_ms);

    /* 메인 루프: 시그널이 막힌 임계 영역에서 일하고, sigsuspend에서만 시그널을 받는다 */
    while (!done) {
        int redraw = 0;
        if (input) {             /* 키를 누르면 일시정지 중에도 바로 다시 그린다 */
            input = 0;
            drain_records(fd);
            redraw = handle_keys();
        }
        if (tick) {              /* 타이머 갱신은 일시정지 중에는 건너뛴다(기록은 계속 모은다) */
            tick = 0;
            drain_records(fd);
            check_alive();
            redraw |= !paused;
        }
        if (redraw && !done) draw(path);
        if (!done) sigsuspend(&old);
    }

    set_ticker(0);
    endwin();
    fcntl(STDIN_FILENO, F_SETFL, stdin_flags);  /* 셸이 non-blocking 입력을 물려받지 않게 복구 */
    sigprocmask(SIG_SETMASK, &old, NULL);
    close(fd);
    unlink(path);
    return 0;
}

static void usage(const char* prog) {
    fprintf(stderr,
            "usage: %s client [socket path]\n"
            "  default path: $%s, or %s\n"
            "  then run apps with %s=<same path> LD_PRELOAD=./libremotecuda.so ./app\n",
            prog, RC_MONITOR_ENV, RC_MONITOR_DEFAULT_PATH, RC_MONITOR_ENV);
}

int main(int argc, char** argv) {
    if (argc >= 2 && strcmp(argv[1], "client") == 0 && argc <= 3) {
        const char* path = argc == 3 ? argv[2] : getenv(RC_MONITOR_ENV);
        if (!path || !*path) path = RC_MONITOR_DEFAULT_PATH;
        return run_client(path);
    }
    if (argc >= 2 && strcmp(argv[1], "server") == 0) {
        fprintf(stderr, "server mode is not implemented yet (needs OP_STATS on the server)\n");
        return 2;
    }
    usage(argv[0]);
    return 2;
}
