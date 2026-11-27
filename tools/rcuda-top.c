/* rcuda-top.c — RemoteCU 모니터 (서버 화면, 클라이언트 화면)
 *
 * 사용법:
 *   rcuda-top server [호스트:포트]        (기본: 127.0.0.1:9998, 서버를 --monitor 9998로 실행)
 *   rcuda-top client [소켓 경로]          (기본: $RCUDA_MONITOR, 없으면 /tmp/rcuda-top.sock)
 *   RCUDA_MONITOR=<같은 경로> LD_PRELOAD=./libremotecuda.so ./vecadd
 *
 * 서버 화면: 갱신할 때마다 서버의 모니터 포트에 OP_STATS를 보내 모든 세션의 상태
 *   (RUN/WAIT/IDLE, GPU 메모리, 작업 수, FIFO 대기·실행 시간)를 받아 표로 그리고,
 *   OP_EVENTS로 세션의 접속·종료·오류 이벤트를 받아 아래 로그 칸에 쌓는다.
 * 클라이언트 화면: libremotecuda.so가 서버 요청마다 보내는 기록(common/monitor.h)을
 *   UNIX datagram 소켓으로 받아 호출 종류별 누적과 최근 호출 목록을 그린다.
 *
 * 이벤트 처리 구조 (7장 이벤트 기반 프로그래밍):
 *   SIGALRM  setitimer 간격 타이머      → tick  : (서버) OP_STATS 요청, 화면 다시 그리기
 *   SIGIO    키보드·기록 소켓(O_ASYNC)   → input : 키 처리, (클라이언트) 기록 읽기
 *   SIGUSR1  다른 프로세스의 kill()      → tick  : 즉시 갱신, 보낸 pid 표시
 *   SIGINT, SIGTERM                     → done  : 터미널 복구 후 종료
 * 핸들러는 플래그만 세운다. curses 함수는 시그널 핸들러에서 안전하게 부를 수 없기 때문이다
 * (man 7 signal-safety). 실제 일은 메인 루프가 시그널을 막은 상태(임계 영역)에서 하고,
 * sigsuspend()로 차단 해제와 대기를 한 번에 한다.
 *
 * 키: space 일시정지  s 느리게  f 빠르게  c 지우기  q 종료   (클라이언트 화면: a 앱 선택)
 */
#define _GNU_SOURCE
#include <ctype.h>
#include "../tui/theme.h"
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <math.h>
#include <netdb.h>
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

#include "../common/io.h"
#include "../common/monitor.h"
#include "../common/monitor_format.h"
#include "../common/process_identity.h"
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
    int connected;
    char endpoint[88];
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
static unsigned long srv_nlog;        /* 서버 화면: 지금까지 받은 이벤트 수 (로그 버퍼 위치 = srv_nlog % LOG_KEEP) */
static unsigned long long ev_lost;    /* 서버 화면: 서버 버퍼가 넘쳐 받지 못한 이벤트 수 */

/* ---- 화면 상태 ---- */

static int sel = -1;                  /* -1: 모든 앱, 그 외: apps[] 번호 */
static int paused;
static int tick_ms = 500;
static int bench_view, history_view, history_scroll;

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
    if (r->op == OP_HELLO && !r->status) {
        a->connected = 1;
        a->exited = 0;
        snprintf(a->endpoint, sizeof a->endpoint, "%s", r->name);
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
    if (y < 0 || y >= LINES || x < 0 || x >= COLS - 1) return;
    attrset((int)theme_text((chtype)attr));
    mvaddnstr(y, x, buf, COLS - x - 1);
    attrset(A_NORMAL);
}

static int row_style(int row, enum theme_pair pair)
{
    chtype style = theme_style(pair);
    if (row >= 0 && row < LINES && COLS > 0)
        mvhline(row, 0, ' ' | style, COLS);
    return (int)style;
}

static void title(const char *mode)
{
    int bar = row_style(0, THEME_BAR);
    put(0, 1, A_BOLD | theme_style(THEME_SELECTED), " RemoteCUDA ");
    put(0, 15, A_BOLD | bar, "%s", mode);
}

typedef struct {
    double local, remote, overhead;
    int times, percent;
} bench_times;

static void bench_metric(int row, const char *name, bench_times value, int passed)
{
    if (!passed || value.times != 3) {
        put(row, 2, 0, "%s: N/A", name);
        return;
    }
    put(row, 2, 0, "%s: local %.3f ms | remote %.3f ms", name, value.local, value.remote);
    if (value.percent) put(row + 1, 4, A_BOLD, "Overhead: %+.2f%%", value.overhead);
    else put(row + 1, 4, 0, "Overhead: N/A");
}

static void draw_benchmark(void)
{
    const char *path = getenv("RCUDA_BENCH_RESULT");
    if (!path || !*path) path = "bench/last-result.status";
    FILE *file = fopen(path, "r");
    char result[16] = "", line[256], key[32];
    int header = 0, end = 0, runs = 0, pairs = 0;
    bench_times total = {0}, launch = {0};
    if (file) {
        while (fgets(line, sizeof line, file)) {
            double v;
            if (strcmp(line, "RCBENCH1\n") == 0) header = 1;
            else if (strcmp(line, "END\n") == 0) end = 1;
            else if (sscanf(line, "APP_RESULT %15s", result) == 1) {}
            else if (sscanf(line, "RUNS %d", &runs) == 1) {}
            else if (sscanf(line, "PAIRS_PASSED %d", &pairs) == 1) {}
            else if (sscanf(line, "%31s %lf", key, &v) == 2 && isfinite(v)) {
                int kernel = strncmp(key, "KERNEL_", 7) == 0;
                bench_times *target = kernel ? &launch : &total;
                const char *field = key + (kernel ? 7 : 0);
                if (strcmp(field, "LOCAL_MS") == 0) { target->local = v; target->times |= 1; }
                if (strcmp(field, "REMOTE_MS") == 0) { target->remote = v; target->times |= 2; }
                if (strcmp(field, "OVERHEAD_PCT") == 0) { target->overhead = v; target->percent = 1; }
            }
        }
        if (ferror(file)) end = 0;
        fclose(file);
    }
    theme_erase();
    title("CLIENT / BENCHMARK");
    put(1, 2, A_DIM, "%s", path);
    int passed = strcmp(result, "PASS") == 0;
    int available = header && end && (passed || strcmp(result, "FAIL") == 0);
    put(3, 1, A_BOLD | row_style(3, THEME_HEADER), "VALIDATION");
    put(4, 2, A_BOLD | theme_style(available ? THEME_ACCENT : THEME_BASE),
        "Application validation: %s", available ? result : "N/A");
    if (available && runs > 0) put(5, 2, 0, "Passed local/remote pairs: %d/%d", pairs, runs);
    put(6, 1, A_BOLD | row_style(6, THEME_HEADER), "TIMING (MEDIAN)");
    bench_metric(7, "Total time", total, available && passed);
    bench_metric(10, "Launch + sync", launch, available && passed);
    if (!available || !passed) put(12, 2, 0, "Overhead: N/A");
    put(LINES - 1, 1, row_style(LINES - 1, THEME_BAR), "[b] Live  [q] Quit");
    refresh();
}

/* Optional status file exposes calls before their completion datagram arrives. */
static void draw_activity(const app_t *app)
{
    char default_path[96], line[512], connection[24] = "";
    const char *path = getenv("RCUDA_CLIENT_STATUS");
    if (!path || !*path) {
        if (!app) return;
        snprintf(default_path, sizeof default_path, "/tmp/rcuda-client-%lu-%u.status",
                 (unsigned long)getuid(), app->pid);
        path = default_path;
    }

    FILE *fp = fopen(path, "r");
    if (!fp) return;
    int header = fgets(line, sizeof line, fp) && strcmp(line, "RCMCLIENT1\n") == 0;
    int in_flight = 0, ended = 0;
    long pid = 0;
    unsigned op = 0;
    unsigned long long sent = 0, received = 0, start = 0, actual_start = 0;
    double last_ms = 0;
    while (header && fgets(line, sizeof line, fp)) {
        if (sscanf(line, "PID %ld", &pid) == 1 ||
            sscanf(line, "PID_START %llu", &start) == 1 ||
            sscanf(line, "OP %u", &op) == 1 ||
            sscanf(line, "INFLIGHT %d", &in_flight) == 1 ||
            sscanf(line, "SENT %llu", &sent) == 1 ||
            sscanf(line, "RECEIVED %llu", &received) == 1 ||
            sscanf(line, "CONNECTION %23s", connection) == 1 ||
            sscanf(line, "ELAPSED_MS %lf", &last_ms) == 1)
            continue;
        if (strcmp(line, "END\n") == 0) { ended = 1; break; }
    }
    fclose(fp);
    if (!ended || pid <= 0 || (app && (unsigned long)pid != app->pid)) return;
    int alive = rc_process_identity(pid, &actual_start);
    if ((alive == 1 && start && actual_start != start) ||
        (app && app->exited && strcmp(connection, "CLOSED") != 0)) return;
    char tx[24], rx[24];
    fmt_bytes(tx, sizeof tx, sent);
    fmt_bytes(rx, sizeof rx, received);
    if (in_flight && alive == 1)
        put(3, 1, A_BOLD | theme_style(THEME_ACCENT), "PID %ld %s | RUNNING %s | TX %s / RX %s",
            pid, connection, op_label(op), tx, rx);
    else
        put(3, 1, A_DIM, "PID %ld %s | Last %s %.3f ms | TX %s / RX %s",
            pid, alive == 0 && strcmp(connection, "CLOSED") != 0 ? "ENDED" : connection,
            op ? op_label(op) : "-", last_ms, tx, rx);
}

static void draw(const char* path) {
    if (bench_view) { draw_benchmark(); return; }
    char b1[32], b2[32], b3[32];
    theme_erase();

    /* 0행: 제목 줄. 경로가 길면 끝부분만 보여 준다 */
    size_t plen = strlen(path);
    const char* shown = plen > 40 ? path + plen - 37 : path;
    title("CLIENT / LIVE");

    /* 1행: 앱 목록 (선택된 항목 강조) */
    int x = 1;
    put(1, x, 0, "apps: ");
    x += 6;
    put(1, x, sel < 0 ? A_BOLD | theme_style(THEME_SELECTED) : 0, "[all]");
    x += 5;
    for (int i = 0; i < napps && x < COLS; i++) {
        char item[64];
        int n = snprintf(item, sizeof item, "%u %.15s (%s)", apps[i].pid, apps[i].comm,
                         apps[i].exited ? "CLOSED / SAVED" : apps[i].connected ? "CONNECTED" : "ACTIVE");
        put(1, x + 2, sel == i ? A_BOLD | theme_style(THEME_SELECTED) : 0, "%s", item);
        x += 2 + n;
    }
    if (!napps) put(1, x, A_DIM, "  waiting for apps run with %s=<socket path>", RC_MONITOR_ENV);
    const app_t *current = sel >= 0 ? &apps[sel] : napps == 1 ? &apps[0] : NULL;
    put(2, 1, A_DIM, "Server %s | socket %s%s | refresh %d ms%s",
        current && *current->endpoint ? current->endpoint : "-", plen > 40 ? "..." : "",
        shown, tick_ms, paused ? " [PAUSED]" : "");

    draw_activity(current);

    /* 4행부터: 호출 종류별 누적 */
    op_stat st[NOPS], total = {0, 0, 0, 0};
    sum_selected(st);
    int y = 4;
    int heading = A_BOLD | row_style(y, THEME_HEADER);
    put(y++, 1, heading, "%-24s %7s %12s %12s %11s %6s", "CALL", "COUNT", "TOTAL TIME", "AVG TIME", "BYTES",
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
    int total_style = A_BOLD | row_style(y, THEME_BAR);
    put(y++, 1, total_style, "%-24s %7llu %12s %12s %11s %6llu", "TOTAL", (unsigned long long)total.count, b1, "", b3,
        (unsigned long long)total.errors);

    /* 최근 호출: 새것부터 */
    y++;
    int call_width = COLS < 100 ? 18 : 22;
    int detail_width = COLS - (47 + call_width);
    if (detail_width > 32) detail_width = 32;
    int show_detail = detail_width >= 8;
    heading = A_BOLD | row_style(y, THEME_HEADER);
    if (show_detail)
        put(y++, 1, heading, "%-12s %7s  %-*s %-*s %10s %10s",
            "RECENT", "PID", call_width, "CALL", detail_width, "DETAIL", "BYTES", "TIME");
    else
        put(y++, 1, heading, "%-12s %7s  %-*s %10s %10s",
            "RECENT", "PID", call_width, "CALL", "BYTES", "TIME");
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
            snprintf(detail, sizeof detail, "%.40s %.22s", kn, r->name);
        }
        if (r->status) snprintf(detail + strlen(detail), sizeof detail - strlen(detail), "%serror %d",
                                detail[0] ? "  " : "", r->status);
        fmt_bytes(b1, sizeof b1, r->bytes);
        fmt_time(b2, sizeof b2, r->dur_ns);
        int style = r->status ? A_BOLD | theme_style(THEME_ACCENT) : 0;
        const char *duration = r->op == OP_BYE ? "-" : b2;
        if (show_detail)
            put(y++, 1, style, "%-12s %7u  %-*.*s %-*.*s %10s %10s", when, r->pid,
                call_width, call_width, op_label(r->op), detail_width, detail_width, detail, b1, duration);
        else
            put(y++, 1, style, "%-12s %7u  %-*.*s %10s %10s", when, r->pid,
                call_width, call_width, op_label(r->op), b1, duration);
    }

    /* 마지막 행: 키 안내와 상태 */
    char extra[64] = "";
    if (usr1_pid) snprintf(extra, sizeof extra, "   SIGUSR1 from pid %d", (int)usr1_pid);
    if (ndropped) snprintf(extra + strlen(extra), sizeof extra - strlen(extra), "   dropped %lu", ndropped);
    put(LINES - 1, 1, row_style(LINES - 1, THEME_BAR), "[b] bench  [a] app  [space] pause  [s/f] speed  [c] clear  [q] quit%s", extra);
    refresh();   /* 가상 화면을 실제 화면에 한 번에 반영 */
}

/* 키를 모두 처리한다. 화면을 바로 다시 그려야 하면 1. a는 클라이언트 화면에서만 쓴다. */
static int handle_keys(int client_mode) {
    int redraw = 0, c;
    while ((c = getch()) != ERR) {
        switch (c) {
        case ' ': paused = !paused; redraw = 1; break;
        case 'b': if (client_mode) { bench_view = !bench_view; redraw = 1; } break;
        case 'h': if (!client_mode) { history_view = !history_view; redraw = 1; } break;
        case KEY_UP: if (history_view && history_scroll > 0) { --history_scroll; redraw = 1; } break;
        case KEY_DOWN: if (history_view && history_scroll < 100) { ++history_scroll; redraw = 1; } break;
        case 's': if (tick_ms * 2 <= MAX_TICK_MS) { tick_ms *= 2; set_ticker(tick_ms); } redraw = 1; break;
        case 'f': if (tick_ms / 2 >= MIN_TICK_MS) { tick_ms /= 2; set_ticker(tick_ms); } redraw = 1; break;
        case 'a': case '\t': if (client_mode) { sel = sel + 1 < napps ? sel + 1 : -1; redraw = 1; } break;
        case 'c':
            if (!client_mode) { srv_nlog = 0; ev_lost = 0; redraw = 1; break; }   /* 서버 화면: 로그 칸 지우기 */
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

/* 시그널 핸들러를 등록하고 curses를 켠다. 끝나면 네 시그널이 막힌 상태이고, old에 원래 마스크가 남는다. */
static void start_events(sigset_t* old) {
    /* 시그널 집합: 핸들러의 sa_mask와 메인 루프의 임계 영역에 같이 쓴다 */
    sigset_t mask;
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

    sigprocmask(SIG_BLOCK, &mask, old);      /* 준비가 끝날 때까지 시그널을 미룬다 */

    setlocale(LC_CTYPE, "");
    initscr();
    cbreak();
    noecho();
    curs_set(0);
    keypad(stdscr, TRUE);
    nodelay(stdscr, TRUE);
    theme_init();
}

static int run_client(const char* path) {
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        fprintf(stderr, "rcuda-top needs a terminal\n");
        return 1;
    }
    int fd = open_socket(path);
    if (fd < 0) return 1;

    sigset_t old;
    start_events(&old);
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
            redraw = handle_keys(1);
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

/* ==== 서버 화면 ==== */

#define MAX_SESS 64

typedef struct {
    rc_session_stat st;
    double gpu_pct;        /* 지난 갱신 이후 GPU를 쓴 시간 비율(%). 처음 보는 세션은 -1 */
} sess_view;

static sess_view sess[MAX_SESS];
static int nsess;
static rc_stats_hdr srv_hdr;
static rc_monitor_detail srv_detail;
static int detail_available, detail_unsupported;
static uint64_t last_fetch_ns;      /* 마지막으로 받은 시각. 0이면 아직 없음 */
static time_t last_fetch_wall;      /* 같은 시각의 벽시계 값 (화면 표시용) */
static char srv_error[128];         /* 비어 있으면 연결 정상 */

#define LOG_KEEP 500                /* 화면 로그로 보관할 이벤트 수 */
#define MAX_EVENTS 256              /* 한 번의 OP_EVENTS 응답에 들어올 수 있는 최대 개수 (서버의 RC_EVENT_KEEP) */
static rc_event logbuf[LOG_KEEP];
static uint64_t ev_since;           /* 마지막으로 받은 이벤트 seq. 다음 요청의 since */

static uint64_t mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* "host:port"를 TCP로 연결한다. 응답이 늦어도 화면이 멈추지 않게 1초 제한을 둔다. */
static int connect_monitor(const char* host, const char* port) {
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    int e = getaddrinfo(host, port, &hints, &res);
    if (e) { snprintf(srv_error, sizeof srv_error, "%s", gai_strerror(e)); return -1; }
    int fd = -1;
    for (struct addrinfo* a = res; a; a = a->ai_next) {
        fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, a->ai_protocol);
        if (fd < 0) continue;
        struct timeval t = {1, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t);
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &t, sizeof t);
        if (connect(fd, a->ai_addr, a->ai_addrlen) == 0) break;
        snprintf(srv_error, sizeof srv_error, "connect: %s", strerror(errno));
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

/* 새 목록을 받는다. GPU %는 같은 세션의 지난 값과 비교해 구한다:
 * (이번 run_ns - 지난 run_ns) / (두 요청 사이의 실제 시간). */
static void merge_sessions(const rc_session_stat* now, uint32_t n, uint64_t t) {
    uint64_t dt = last_fetch_ns ? t - last_fetch_ns : 0;
    sess_view next[MAX_SESS];
    int nn = 0;
    for (uint32_t i = 0; i < n && nn < MAX_SESS; i++) {
        sess_view* v = &next[nn++];
        v->st = now[i];
        v->gpu_pct = -1;
        if (now[i].state == RC_STATE_CLOSED) continue;
        for (int j = 0; j < nsess; j++) {
            if (sess[j].st.id != now[i].id) continue;
            if (dt && now[i].run_ns >= sess[j].st.run_ns)
                v->gpu_pct = 100.0 * (double)(now[i].run_ns - sess[j].st.run_ns) / (double)dt;
            break;
        }
    }
    memcpy(sess, next, sizeof(sess_view) * (size_t)nn);
    nsess = nn;
}

/* OP_EVENTS 요청 하나: ev_since 뒤의 이벤트를 받아 로그 버퍼에 붙인다. 실패하면 -1. */
static int fetch_events(int fd) {
    struct { rc_req_hdr h; uint64_t since; } req = {{OP_EVENTS, 0, sizeof(uint64_t)}, ev_since};
    rc_resp_hdr resp;
    static struct { rc_events_hdr hdr; rc_event e[MAX_EVENTS]; } body;
    if (rc_send_all(fd, &req, sizeof req) || rc_recv_all(fd, &resp, sizeof resp)) {
        snprintf(srv_error, sizeof srv_error, "lost connection: %s", strerror(errno));
        return -1;
    }
    if (resp.status || resp.len < sizeof body.hdr || resp.len > sizeof body ||
        rc_recv_all(fd, &body, (size_t)resp.len) ||
        resp.len != sizeof body.hdr + (uint64_t)body.hdr.nevents * sizeof body.e[0]) {
        snprintf(srv_error, sizeof srv_error, "bad event reply (status %d)", resp.status);
        return -1;
    }
    if (body.hdr.last_seq < ev_since) {   /* 서버가 다시 시작해 seq가 처음부터: 다음 갱신에 처음부터 받는다 */
        ev_since = 0;
        return 0;
    }
    ev_lost += body.hdr.lost;
    for (uint32_t i = 0; i < body.hdr.nevents; i++) {
        logbuf[srv_nlog++ % LOG_KEEP] = body.e[i];
        ev_since = body.e[i].seq;
    }
    return 0;
}

static int fetch_detail(int fd)
{
    if (detail_unsupported) return 0;
    rc_req_hdr req = {OP_MONITOR_DETAIL, 0, 0};
    rc_resp_hdr resp;
    detail_available = 0;
    if (rc_send_all(fd, &req, sizeof req) || rc_recv_all(fd, &resp, sizeof resp)) return -1;
    if (resp.status == 1 && !resp.len) {
        detail_unsupported = 1;
        return -1;  /* Older server closes an unknown request. Reconnect on the next tick. */
    }
    if (resp.status || resp.len != sizeof srv_detail ||
        rc_recv_all(fd, &srv_detail, sizeof srv_detail) ||
        srv_detail.nsessions > RC_MONITOR_DETAIL_MAX ||
        srv_detail.nqueued > RC_MONITOR_DETAIL_MAX) return -1;
    detail_available = 1;
    return 0;
}

/* OP_STATS 요청 하나. 실패하면 연결을 닫고 다음 틱에 다시 연결한다. */
static void fetch_stats(int* fd, const char* host, const char* port) {
    if (*fd < 0) {
        *fd = connect_monitor(host, port);
        if (*fd < 0) return;
    }
    rc_req_hdr req = {OP_STATS, 0, 0};
    rc_resp_hdr resp;
    struct { rc_stats_hdr hdr; rc_session_stat s[MAX_SESS]; } body;
    if (rc_send_all(*fd, &req, sizeof req) || rc_recv_all(*fd, &resp, sizeof resp)) {
        snprintf(srv_error, sizeof srv_error, "lost connection: %s",
                 errno == EAGAIN ? "no reply within 1 s" : strerror(errno));
        goto fail;
    }
    if (resp.status || resp.len < sizeof body.hdr || resp.len > sizeof body) {
        snprintf(srv_error, sizeof srv_error, "bad reply (status %d, %llu bytes) - is this the monitor port?",
                 resp.status, (unsigned long long)resp.len);
        goto fail;
    }
    if (rc_recv_all(*fd, &body, (size_t)resp.len)) {
        snprintf(srv_error, sizeof srv_error, "lost connection: %s", strerror(errno));
        goto fail;
    }
    if (resp.len != sizeof body.hdr + (uint64_t)body.hdr.nsessions * sizeof body.s[0]) {
        snprintf(srv_error, sizeof srv_error, "bad reply length");
        goto fail;
    }
    uint64_t t = mono_ns();
    srv_hdr = body.hdr;
    merge_sessions(body.s, body.hdr.nsessions, t);
    last_fetch_ns = t;
    last_fetch_wall = time(NULL);
    srv_error[0] = '\0';
    if (fetch_events(*fd)) goto fail;
    if (fetch_detail(*fd)) goto fail;
    return;
fail:
    detail_available = 0;
    close(*fd);
    *fd = -1;
}

static void format_kst(char *out, size_t size, time_t utc, const char *format)
{
    struct tm kst;
    time_t shifted = utc + 9 * 3600;
    if (!gmtime_r(&shifted, &kst) || !strftime(out, size, format, &kst))
        snprintf(out, size, "-");
}

static const char* state_label(uint32_t st) {
    switch (st) {
    case RC_STATE_IDLE: return "IDLE";
    case RC_STATE_WAIT: return "WAIT";
    case RC_STATE_RUN:  return "RUN";
    case RC_STATE_CLOSED: return "CLOSED";
    default:            return "?";
    }
}

static const char* status_label(int st) {
    switch (st) {
    case 1:   return "invalid value";
    case 2:   return "out of memory";
    case 3:   return "initialization error";
    case 98:  return "invalid function";
    case 999: return "unknown error";
    default:  return "error";
    }
}

/* 이벤트 하나를 한 줄로. 좁은 화면에서는 closed 줄의 대기 시간을 뺀다. */
static void format_event(char* out, size_t cap, const rc_event* e, int wide) {
    time_t sec = (time_t)(e->time_ns / 1000000000ULL);
    char when[24], b1[32], b2[32], b3[32];
    format_kst(when, sizeof when, sec, "%Y-%m-%d %H:%M:%S");
    int n = snprintf(out, cap, "%s  sid %-3llu pid %-7u ", when, (unsigned long long)e->session, e->pid);
    if (n < 0 || (size_t)n >= cap) return;
    switch (e->kind) {
    case RC_EVENT_CONNECT:
        snprintf(out + n, cap - n, "connected");
        break;
    case RC_EVENT_CLOSE:
        fmt_time(b1, sizeof b1, e->b);
        fmt_time(b2, sizeof b2, e->c);
        if (e->d) fmt_bytes(b3, sizeof b3, e->d);
        else snprintf(b3, sizeof b3, "0 MB");
        if (wide)
            snprintf(out + n, cap - n, "closed  jobs %llu  peak %s  wait %s  run %s", (unsigned long long)e->a,
                     b3, b1, b2);
        else
            snprintf(out + n, cap - n, "closed  jobs %llu  peak %s  run %s", (unsigned long long)e->a, b3, b2);
        break;
    case RC_EVENT_ERROR:
        fmt_bytes(b1, sizeof b1, e->a);
        if (e->status == 1 || e->status == 2 || e->status == 3 || e->status == 98 || e->status == 999)
            snprintf(out + n, cap - n, "ERROR   %s %s: %s", op_label(e->op), b1, status_label(e->status));
        else
            snprintf(out + n, cap - n, "ERROR   %s %s: status %d", op_label(e->op), b1, e->status);
        break;
    default:
        snprintf(out + n, cap - n, "event %u", e->kind);
    }
}

static void draw_history(void)
{
    const char *path = getenv("RCUDA_SERVER_LOG");
    if (!path || !*path) path = RC_DEFAULT_SERVER_LOG;
    theme_erase();
    title("SERVER / HISTORY  [KST]");
    FILE *file = fopen(path, "r");
    int row = 4;
    put(3, 1, A_BOLD | row_style(3, THEME_HEADER), "EVENT LOG (KST)");
    if (file) {
        put(1, 1, A_DIM, "%s", path);
        char data[65536];
        size_t length = 0;
        long end = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
        long start = end > (long)sizeof data ? end - (long)sizeof data : 0;
        if (end >= 0 && fseek(file, start, SEEK_SET) == 0)
            length = fread(data, 1, (size_t)(end - start), file);
        fclose(file);
        size_t first = 0;
        if (start) {
            while (first < length && data[first] != '\n') ++first;
            if (first < length) ++first;
        }
        while (length > first && data[length - 1] != '\n') --length;
        const char *history_lines[128];
        int count = 0;
        while (length > first && count < 128) {
            size_t end_line = --length;
            while (length > first && data[length - 1] != '\n') --length;
            data[end_line] = '\0';
            if (end_line > length) history_lines[count++] = data + length;
        }
        int visible = LINES > 5 ? LINES - 5 : 1;
        if (history_scroll > count - visible)
            history_scroll = count > visible ? count - visible : 0;
        for (int i = history_scroll; i < count && row < LINES - 1; ++i) {
            struct tm utc = {0};
            char when[24];
            if (strlen(history_lines[i]) >= 25 && strptime(history_lines[i], "%Y-%m-%dT%H:%M:%S", &utc)) {
                format_kst(when, sizeof when, timegm(&utc), "%Y-%m-%d %H:%M:%S");
                put(row++, 1, 0, "%s%s", when, history_lines[i] + 24);
            } else put(row++, 1, 0, "%s", history_lines[i]);
        }
    } else {
        put(1, 1, A_DIM, "Server event buffer | local history file unavailable: %s", path);
        unsigned long count = srv_nlog < LOG_KEEP ? srv_nlog : LOG_KEEP;
        int visible = LINES > 5 ? LINES - 5 : 1;
        int limit = count > (unsigned long)visible ? (int)count - visible : 0;
        if (history_scroll > limit) history_scroll = limit;
        for (unsigned long i = (unsigned long)history_scroll; i < count && row < LINES - 1; ++i) {
            char line[200];
            format_event(line, sizeof line, &logbuf[(srv_nlog - 1 - i) % LOG_KEEP], COLS >= 106);
            put(row++, 1, 0, "%s", line);
        }
    }
    if (row == 4) put(row, 1, A_DIM, "No events yet.");
    put(LINES - 1, 1, row_style(LINES - 1, THEME_BAR), "[h] Live  [Up/Down] Browse  [q] Quit");
    refresh();
}

/* 화면 배치 (위에서부터):
 *   0 제목, 1 요약, 3 표 머리, 4.. 세션 행, 빈 줄, EVENTS 머리, 로그 행 ..., LINES-2 범례, LINES-1 키 안내
 * 세션 행과 로그 행은 남은 높이를 나눠 쓴다. 폭이 106칸보다 좁으면 메모리 막대를 빼고 열을 줄인다. */
static void draw_server(const char* target) {
    if (history_view) { draw_history(); return; }
    char b1[32], b2[32], when[32] = "-";
    int wide = COLS >= 110;
    theme_erase();
    title("SERVER / LIVE");
    put(2, 1, A_DIM, "%s  refresh %d ms%s", target, tick_ms,
        paused ? "   [PAUSED]" : "");

    uint64_t used = 0;
    int live = 0;
    for (int i = 0; i < nsess; i++)
        if (sess[i].st.state != RC_STATE_CLOSED) { used += sess[i].st.used; live++; }
    if (last_fetch_ns) {
        format_kst(when, sizeof when, last_fetch_wall, "%H:%M:%S");
    }
    if (used) fmt_bytes(b1, sizeof b1, used);
    else snprintf(b1, sizeof b1, "0 MB");
    if (srv_error[0]) put(1, 1, A_BOLD | theme_style(THEME_ACCENT), "%s   (retrying every refresh)", srv_error);
    else if (wide) put(1, 1, 0, "sessions %d/%u   waiting in FIFO %u   GPU memory in use %s   updated %s", live,
                       srv_hdr.max_clients, srv_hdr.queue_len, b1, when);
    else put(1, 1, 0, "sessions %d/%u  FIFO %u  GPU mem %s  at %s", live, srv_hdr.max_clients, srv_hdr.queue_len,
             b1, when);

    /* 높이 나누기: 로그 칸에 남은 높이의 1/3 이상(최소 3줄)을 남긴다 */
    int body_top = 5, body_bottom = LINES - 3;          /* 세션 행부터 로그 마지막 행까지 */
    int room = body_bottom - body_top + 1 - 2;          /* 빈 줄 + EVENTS 머리 제외 */
    int min_log = room / 3 > 3 ? room / 3 : 3;
    int sess_rows = nsess ? nsess : 1;
    if (sess_rows > room - min_log) sess_rows = room - min_log > 1 ? room - min_log : 1;

    if (detail_available && !srv_error[0]) {
        char order[384] = "";
        size_t used = 0;
        for (uint32_t i = 0; i < srv_detail.nqueued; ++i)
            used += (size_t)snprintf(order + used, sizeof order - used, "%s#%llu",
                       i ? " > " : "", (unsigned long long)srv_detail.queue[i]);
        put(3, 1, used ? theme_style(THEME_ACCENT) : A_DIM, "FIFO order: %s", used ? order : "(empty)");
    }
    int y = 4;
    int heading = A_BOLD | row_style(y, THEME_HEADER);
    if (wide)
        put(y++, 1, heading, "%4s %8s  %-6s %6s %-30s %6s %9s %6s %10s %10s", "SID", "PID", "STATE", "REQ", "GPU MEMORY",
            "ALLOCS", "JOBS", "GPU %", "AVG WAIT", "AVG RUN");
    else
        put(y++, 1, heading, "%4s %7s %-6s %5s %12s %6s %6s %5s %9s %9s", "SID", "PID", "STATE", "REQ", "GPU MEMORY", "ALLOCS",
            "JOBS", "GPU%", "AVG WAIT", "AVG RUN");
    for (int i = 0; i < nsess && i < sess_rows; i++) {
        if (i == sess_rows - 1 && nsess > sess_rows) {
            put(y++, 1, A_DIM, "  ... %d more sessions (make the terminal taller)", nsess - i);
            break;
        }
        const rc_session_stat* s = &sess[i].st;
        char requests[24] = "-";
        if (detail_available)
            for (uint32_t j = 0; j < srv_detail.nsessions; ++j)
                if (srv_detail.sessions[j].id == s->id)
                    snprintf(requests, sizeof requests, "%llu",
                             (unsigned long long)srv_detail.sessions[j].requests);
        double frac = s->quota ? (double)s->used / (double)s->quota : 0;
        char mem[48], pct[16];
        if (wide) {
            char bar[11];
            int fill = (int)(frac * 10 + 0.5);
            for (int k = 0; k < 10; k++) bar[k] = k < fill ? '#' : '.';
            bar[10] = '\0';
            snprintf(mem, sizeof mem, "%6.1f/%3.0f MB [%s] %3.0f%%", s->used / 1048576.0, s->quota / 1048576.0,
                     bar, frac * 100);
        } else {
            snprintf(mem, sizeof mem, "%5.1f/%3.0f MB", s->used / 1048576.0, s->quota / 1048576.0);
        }
        if (sess[i].gpu_pct < 0) snprintf(pct, sizeof pct, "-");
        else snprintf(pct, sizeof pct, "%.0f", sess[i].gpu_pct > 100 ? 100 : sess[i].gpu_pct);
        fmt_time(b1, sizeof b1, s->jobs ? s->wait_ns / s->jobs : 0);
        fmt_time(b2, sizeof b2, s->jobs ? s->run_ns / s->jobs : 0);
        int attr = s->state == RC_STATE_RUN ? A_BOLD | theme_style(THEME_ACCENT)
                 : s->state == RC_STATE_CLOSED ? A_DIM : 0;
        if (!attr && i % 2) attr = row_style(y, THEME_STRIPE);
        if (wide)
            put(y++, 1, attr, "%4llu %8u  %-6s %6s %-30s %6llu %9llu %6s %10s %10s", (unsigned long long)s->id,
                s->pid, state_label(s->state), requests, mem, (unsigned long long)s->nallocs, (unsigned long long)s->jobs,
                pct, b1, b2);
        else
            put(y++, 1, attr, "%4llu %7u %-6s %5s %12s %6llu %6llu %5s %9s %9s", (unsigned long long)s->id, s->pid,
                state_label(s->state), requests, mem, (unsigned long long)s->nallocs, (unsigned long long)s->jobs, pct, b1,
                b2);
    }
    if (!nsess) put(y++, 1, A_DIM, "%s", srv_error[0] ? "" : "no sessions - run an app with LD_PRELOAD=./libremotecuda.so");

    /* 로그 칸: 가장 새 이벤트가 맨 아래 */
    int log_head = body_top + sess_rows + 1;
    char lost[80] = "";
    if (ev_lost) snprintf(lost, sizeof lost, "   (%llu not received: server log overflowed)", ev_lost);
    put(log_head, 1, A_BOLD | row_style(log_head, THEME_HEADER), "EVENTS (KST)%s", lost);
    int rows = body_bottom - log_head;
    unsigned long have = srv_nlog < LOG_KEEP ? srv_nlog : LOG_KEEP;
    unsigned long show = have < (unsigned long)(rows > 0 ? rows : 0) ? have : (unsigned long)(rows > 0 ? rows : 0);
    for (unsigned long k = 0; k < show; k++) {
        const rc_event* e = &logbuf[(srv_nlog - show + k) % LOG_KEEP];
        char line[200];
        format_event(line, sizeof line, e, wide);
        put(log_head + 1 + (int)k, 1, e->kind == RC_EVENT_ERROR ? A_BOLD | theme_style(THEME_ACCENT) : 0, "%s", line);
    }
    if (!have) put(log_head + 1, 1, A_DIM, "no events yet");

    if (wide)
        put(LINES - 2, 1, A_DIM, "RUN: using the GPU now  WAIT: queued in FIFO  IDLE: no request  "
            "CLOSED: ended, kept 5 s, memory = peak");
    else
        put(LINES - 2, 1, A_DIM, "RUN=on GPU  WAIT=in FIFO  IDLE=no request  CLOSED=ended (memory=peak)");

    char extra[64] = "";
    if (usr1_pid) snprintf(extra, sizeof extra, "   SIGUSR1 from pid %d", (int)usr1_pid);
    put(LINES - 1, 1, row_style(LINES - 1, THEME_BAR), "[h] history  [space] pause  [s/f] speed  [c] clear  [q] quit%s", extra);
    refresh();
}

static int run_server(const char* target) {
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        fprintf(stderr, "rcuda-top needs a terminal\n");
        return 1;
    }
    /* "host:port" / "port" 나누기. IPv6 주소는 "[::1]:9998" */
    char host[256] = "127.0.0.1", port[16] = "9998";
    const char* colon = strrchr(target, ':');
    if (target[0] == '[') {
        const char* close_br = strchr(target, ']');
        if (!close_br || close_br[1] != ':') { fprintf(stderr, "bad address %s\n", target); return 2; }
        snprintf(host, sizeof host, "%.*s", (int)(close_br - target - 1), target + 1);
        snprintf(port, sizeof port, "%s", close_br + 2);
    } else if (colon) {
        snprintf(host, sizeof host, "%.*s", (int)(colon - target), target);
        snprintf(port, sizeof port, "%s", colon + 1);
    } else {
        snprintf(port, sizeof port, "%s", target);
    }

    sigset_t old;
    start_events(&old);
    int stdin_flags = enable_async(STDIN_FILENO);   /* 서버 화면에서 SIGIO는 키보드에서만 온다 */
    if (stdin_flags < 0) {
        endwin();
        perror("fcntl O_ASYNC");
        return 1;
    }
    char shown[300];
    snprintf(shown, sizeof shown, strchr(host, ':') ? "[%s]:%s" : "%s:%s", host, port);
    int fd = -1;
    set_ticker(tick_ms);

    /* 클라이언트 화면과 같은 구조: 임계 영역에서 일하고 sigsuspend에서만 시그널을 받는다 */
    while (!done) {
        int redraw = 0;
        if (input) {
            input = 0;
            redraw = handle_keys(0);
        }
        if (tick) {              /* 일시정지 중에는 요청도 보내지 않는다(화면이 멈춘 그대로) */
            tick = 0;
            if (!paused) { fetch_stats(&fd, host, port); redraw = 1; }
        }
        if (redraw && !done) draw_server(shown);
        if (!done) sigsuspend(&old);
    }

    set_ticker(0);
    endwin();
    fcntl(STDIN_FILENO, F_SETFL, stdin_flags);
    sigprocmask(SIG_SETMASK, &old, NULL);
    if (fd >= 0) close(fd);
    return 0;
}

static void usage(const char* prog) {
    fprintf(stderr,
            "usage: %s server [host:port]    (default 127.0.0.1:9998; start the server with --monitor 9998)\n"
            "       %s client [socket path]\n"
            "  default path: $%s, or %s\n"
            "  then run apps with %s=<same path> LD_PRELOAD=./libremotecuda.so ./app\n",
            prog, prog, RC_MONITOR_ENV, RC_MONITOR_DEFAULT_PATH, RC_MONITOR_ENV);
}

int main(int argc, char** argv) {
    if (argc >= 2 && strcmp(argv[1], "client") == 0 && argc <= 3) {
        const char* path = argc == 3 ? argv[2] : getenv(RC_MONITOR_ENV);
        if (!path || !*path) path = RC_MONITOR_DEFAULT_PATH;
        return run_client(path);
    }
    if (argc >= 2 && strcmp(argv[1], "server") == 0 && argc <= 3)
        return run_server(argc == 3 ? argv[2] : "127.0.0.1:9998");
    usage(argv[0]);
    return 2;
}
