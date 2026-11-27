#define _POSIX_C_SOURCE 200809L
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include "../common/monitor.h"

#include "../common/process_identity.h"
#include "panels.h"

typedef struct {
    double local, remote, overhead;
    unsigned fields;
} Comparison;

typedef struct { unsigned long long count, ns, bytes; } CallTotals;

typedef struct {
    unsigned op;
    int status;
    unsigned long long seq, start_ns, ns, bytes;
    char kernel[88], grid[88];
} RecentCall;

typedef struct {
    long pid;
    unsigned long long pid_start;
    char server[300];
    char connection[16];
    unsigned op;
    int in_flight,status;
    unsigned long long requests,sent,received;
    double elapsed;
    int valid;
    int bench_valid;
    char app_result[16];
    int runs, pairs_passed;
    Comparison wall, kernel;
    CallTotals calls[RC_CALL_TYPES];
    RecentCall recent[RC_RECENT_CALLS];
    int recent_count;
} Snapshot;
static const char *op_name(unsigned op) {
    switch(op){
        case 1:return "HELLO";case 2:return "REGISTER_FATBIN";
        case 3:return "REGISTER_FUNC";case 4:return "cudaMalloc";
        case 5:return "cudaMemcpy H2D";case 6:return "cudaLaunchKernel";
        case 7:return "cudaMemcpy D2H";case 8:return "cudaFree";
        case 9:return "BYE";case 10:return "cudaMemcpy D2D";
        case 11:return "cudaMemset";case 12:return "cudaDeviceSynchronize";
        default:return "-";
    }
}
static int load(const char *path,Snapshot *out){
    FILE *fp=fopen(path,"r");if(!fp)return -1;
    char line[512];Snapshot s={0};
    while(fgets(line,sizeof(line),fp)){
        unsigned op;
        CallTotals total;
        RecentCall detail = {0};
        if (sscanf(line, "CALL %u %llu %llu %llu", &op, &total.count, &total.ns, &total.bytes) == 4) {
            if (op < RC_CALL_TYPES) s.calls[op] = total;
        } else if (strncmp(line, "RECENT ", 7) == 0) {
            if (s.recent_count < RC_RECENT_CALLS &&
                sscanf(line, "RECENT %llu %u %d %llu %llu %llu\t%87[^\t]\t%87[^\r\n]",
                       &detail.seq, &detail.op, &detail.status, &detail.start_ns, &detail.ns,
                       &detail.bytes, detail.kernel, detail.grid) == 8)
                s.recent[s.recent_count++] = detail;
        } else if(strncmp(line,"RCMCLIENT1",10)==0)s.valid=1;
        else if(sscanf(line,"PID %ld",&s.pid)==1){}
        else if(sscanf(line,"PID_START %llu",&s.pid_start)==1){}
        else if(sscanf(line,"CONNECTION %15s",s.connection)==1){}
        else if(strncmp(line,"SERVER ",7)==0){
            snprintf(s.server,sizeof(s.server),"%.*s",(int)sizeof(s.server)-1,line+7);
            s.server[strcspn(s.server,"\r\n")]=0;
        }
        else if(sscanf(line,"OP %u",&s.op)==1){}
        else if(sscanf(line,"INFLIGHT %d",&s.in_flight)==1){}
        else if(sscanf(line,"REQUESTS %llu",&s.requests)==1){}
        else if(sscanf(line,"SENT %llu",&s.sent)==1){}
        else if(sscanf(line,"RECEIVED %llu",&s.received)==1){}
        else if(sscanf(line,"STATUS %d",&s.status)==1){}
        else if(sscanf(line,"ELAPSED_MS %lf",&s.elapsed)==1){}
    }
    fclose(fp);
    if(!s.valid)return -1;
    *out=s;return 0;
}
static const char *benchmark_path(void)
{
    const char *path = getenv("RCUDA_BENCH_RESULT");
    return path && *path ? path : "bench/last-result.status";
}

static void load_benchmark(Snapshot *s){
    FILE *fp=fopen(benchmark_path(),"r");if(!fp)return;
    char line[256], key[32];
    int header = 0, end = 0;
    while(fgets(line,sizeof(line),fp)){
        if(strncmp(line,"RCBENCH1",8)==0)header=1;
        else if (strcmp(line, "END\n") == 0 || strcmp(line, "END") == 0) end = 1;
        else if(sscanf(line,"APP_RESULT %15s",s->app_result)==1){}
        else if(sscanf(line,"RUNS %d",&s->runs)==1){}
        else if(sscanf(line,"PAIRS_PASSED %d",&s->pairs_passed)==1){}
        else {
            double value;
            if (sscanf(line, "%31s %lf", key, &value) != 2 || !isfinite(value)) continue;
            char *metric = key;
            Comparison *comparison = &s->wall;
            if (strncmp(metric, "KERNEL_", 7) == 0) {
                metric += 7;
                comparison = &s->kernel;
            }
            if (strcmp(metric, "LOCAL_MS") == 0) {
                comparison->local = value;
                comparison->fields |= 1;
            } else if (strcmp(metric, "REMOTE_MS") == 0) {
                comparison->remote = value;
                comparison->fields |= 2;
            } else if (strcmp(metric, "OVERHEAD_PCT") == 0) {
                comparison->overhead = value;
                comparison->fields |= 4;
            }
        }
    }
    s->bench_valid = header && end && !ferror(fp) &&
        (strcmp(s->app_result, "PASS") == 0 || strcmp(s->app_result, "FAIL") == 0);
    fclose(fp);
}

enum SessionState { SESSION_UNKNOWN, SESSION_CONNECTING, SESSION_CONNECTED,
                    SESSION_CLOSED, SESSION_FAILED, SESSION_ENDED, SESSION_LEGACY };

static enum SessionState session_state(const Snapshot *snapshot)
{
    if (strcmp(snapshot->connection, "FAILED") == 0) return SESSION_FAILED;
    if (strcmp(snapshot->connection, "CLOSED") == 0) return SESSION_CLOSED;

    unsigned long long started = 0;
    int identity = rc_process_identity(snapshot->pid, &started);
    if (identity == 0 || (identity == 1 && snapshot->pid_start && snapshot->pid_start != started))
        return SESSION_ENDED;
    if (!*snapshot->connection) return SESSION_LEGACY;
    if (identity != 1 || !snapshot->pid_start) return SESSION_UNKNOWN;
    if (strcmp(snapshot->connection, "CONNECTING") == 0) return SESSION_CONNECTING;
    if (strcmp(snapshot->connection, "CONNECTED") == 0) return SESSION_CONNECTED;
    return SESSION_UNKNOWN;
}

static const char *session_label(enum SessionState state)
{
    switch (state) {
    case SESSION_CONNECTING: return "CONNECTING";
    case SESSION_CONNECTED: return "CONNECTED";
    case SESSION_CLOSED: return "CLOSED / SAVED";
    case SESSION_FAILED: return "CONNECTION FAILED / SAVED";
    case SESSION_ENDED: return "CLIENT ENDED / SAVED";
    case SESSION_LEGACY: return "LEGACY SNAPSHOT / CONNECTION UNKNOWN";
    default: return "CONNECTION UNKNOWN / SAVED";
    }
}

static void frame(int bench, int bench_only, const char *path, const char *status, int pair)
{
    chtype banner = color(BANNER);
    chtype selected = color(SELECTED);
    band(0, 0, COLS, banner | A_BOLD);
    write_at(0, 2, COLS - 4, banner | A_BOLD, "RemoteCUDA  /  CLIENT");
    int badge_width = (int)strlen(status);
    if (COLS - badge_width - 3 >= 24)
        write_at(0, COLS - badge_width - 2, badge_width, A_BOLD | color(pair), "%s", status);

    if (!bench_only)
        write_at(2, 2, 8, bench ? A_DIM : selected, "  LIVE  ");
    write_at(2, bench_only ? 2 : 11, 13, bench ? selected : A_DIM, "  BENCHMARK  ");
    write_at(3, 2, COLS - 4, A_DIM, "%s", path);

    band(LINES - 1, 0, COLS, banner);
    write_at(LINES - 1, 2, COLS - 4, banner, "%s",
             bench_only ? "[q] Quit" : bench ? "[b] Live [d] Calls [q] Quit" : "[d] Calls [b] Bench [q] Quit");
}

static void format_bytes(char *out, size_t size, unsigned long long bytes, int width)
{
    int length = snprintf(out, size, "%llu B", bytes);
    if (length <= width) return;
    const char *units[] = {"KiB", "MiB", "GiB", "TiB", "PiB", "EiB"};
    double value = (double)bytes / 1024.0;
    unsigned unit = 0;
    while (value >= 1024.0 && unit + 1 < sizeof units / sizeof units[0]) {
        value /= 1024.0;
        ++unit;
    }
    if (snprintf(out, size, "%.1f %s", value, units[unit]) > width)
        snprintf(out, size, "%.0f %s", value, units[unit]);
}

static void display_live(const Snapshot *s, const char *path, int rate, int paused)
{
    enum SessionState state = s->valid ? session_state(s) : SESSION_UNKNOWN;
    int pair = state == SESSION_CONNECTED ? SUCCESS : state == SESSION_FAILED ? FAILURE :
               state == SESSION_CLOSED ? BORDER : WAITING;
    frame(0, 0, path, s->valid ? session_label(state) : "WAITING", pair);
    write_at(2, 25, COLS - 27, A_DIM, "%.2fs%s", rate / 1000.0, paused ? " PAUSED" : "");
    if (COLS >= 78)
        write_at(LINES - 1, 34, COLS - 36, color(BANNER),
                 "[Space] Pause [s/f] Speed");

    Panel requests = {4, 1, 3, (COLS - 6) / 3};
    Panel sent = {4, requests.x + requests.w + 1, 3, requests.w};
    Panel received = {4, sent.x + sent.w + 1, 3, COLS - sent.x - sent.w - 2};
    char count[24] = "-", tx[24] = "-", rx[24] = "-";
    if (s->valid) {
        snprintf(count, sizeof count, "%llu", s->requests);
        format_bytes(tx, sizeof tx, s->sent, sent.w - 4);
        format_bytes(rx, sizeof rx, s->received, received.w - 4);
    }
    card(requests, "REQUESTS", SUCCESS, count);
    card(sent, "SENT", BORDER, tx);
    card(received, "RECEIVED", BORDER, rx);

    Panel connection = {7, 1, 4, COLS - 2};
    draw_panel_border(connection, "CONNECTION");
    int width = connection.w - 4;
    if (!s->valid) {
        write_at(8, 3, width, A_BOLD | color(WAITING), "Waiting for a client status file.");
        write_at(9, 3, width, A_DIM, "Start a client with RCUDA_METRICS=1.");
    } else {
        write_at(8, 3, width, A_BOLD | color(pair), "%s", session_label(state));
        write_at(9, 3, width, A_NORMAL, "PID %ld | Server %s", s->pid, s->server);
    }

    Panel call = {11, 1, 6, COLS - 2};
    draw_panel_border(call, "CUDA CALL");
    if (!s->valid) {
        write_at(12, 3, width, A_DIM, "No calls recorded.");
        return;
    }
    const char *activity = "WAITING";
    int running = s->in_flight && (state == SESSION_CONNECTED || state == SESSION_CONNECTING);
    if (running)
        activity = "IN PROGRESS";
    else if (s->in_flight)
        activity = state == SESSION_FAILED || state == SESSION_ENDED ? "INTERRUPTED" : "SAVED CALL";
    else if (s->requests)
        activity = "LAST COMPLETED";

    write_at(12, 3, width, A_BOLD | color(running ? SUCCESS : BORDER), "%s", op_name(s->op));
    write_at(13, 3, width, A_DIM, "%s", activity);
    if (s->requests) {
        write_at(14, 3, width, color(s->status ? FAILURE : SUCCESS),
                 "Last API: %s (%d)", s->status ? "FAIL" : "SUCCESS", s->status);
        write_at(15, 3, width, A_NORMAL, "Last round-trip: %.3f ms", s->elapsed);
    }
}

static void display_calls(const Snapshot *s, const Snapshot *baseline, const char *path,
                          int paused, int rate, int *call_scroll, int *recent_scroll)
{
    frame(1, 0, path, s->valid ? session_label(session_state(s)) : "WAITING", BORDER);
    write_at(2, 2, COLS - 4, A_NORMAL, " LIVE   CALLS   BENCHMARK ");
    write_at(2, 8, 9, A_BOLD | (color(SELECTED)), "  CALLS  ");
    write_at(3, 2, COLS - 4, A_DIM, "PID %ld | %s | %.2fs%s", s->pid,
             s->valid ? s->server : "-", rate / 1000.0, paused ? " PAUSED" : "");
    band(LINES - 1, 0, COLS, color(BANNER));
    write_at(LINES - 1, 2, COLS - 4, color(BANNER),
             "[d] Live [b] Bench [c] Clear [q] Quit");
    if (COLS >= 74)
        write_at(LINES - 1, 41, COLS - 43, color(BANNER),
                 "[Space] Pause [s/f] Speed");

    Panel summary = {4, 1, (LINES - 6) / 2, COLS - 2};
    Panel recent = {summary.y + summary.h, 1, LINES - 1 - summary.y - summary.h, COLS - 2};
    int width = summary.w - 4;
    int name_width = width >= 58 ? 24 : width - 23;
    chtype heading = color(HEADING);
    draw_panel_border(summary, "CALL TOTALS  [Up/Down]");
    draw_panel_border(recent, "RECENT  [Left/Right]");

    band(5, 2, summary.w - 2, heading);
    write_at(5, 3, width, heading, "%-*s %5s %9s %7s",
             name_width, "CALL", "COUNT", "TOTAL ms", "BYTES");
    int used_baseline = baseline->valid && s->pid == baseline->pid &&
                        s->pid_start == baseline->pid_start && s->requests >= baseline->requests;
    int visible[RC_CALL_TYPES], count = 0;
    for (unsigned i = 1; i < RC_CALL_TYPES; ++i)
        if (s->calls[i].count > (used_baseline ? baseline->calls[i].count : 0))
            visible[count++] = i;

    int slots = summary.h - 3;
    if (*call_scroll + slots > count) *call_scroll = count > slots ? count - slots : 0;
    if (!count)
        write_at(6, 3, width, A_DIM, "No call totals for this interval.");
    for (int row = 0; row < slots && row + *call_scroll < count; ++row) {
        int op = visible[row + *call_scroll];
        CallTotals value = s->calls[op];
        if (used_baseline) {
            value.count -= baseline->calls[op].count;
            value.ns -= baseline->calls[op].ns;
            value.bytes -= baseline->calls[op].bytes;
        }
        char bytes[24] = "-";
        if (value.bytes) format_bytes(bytes, sizeof bytes, value.bytes, 7);
        write_at(6 + row, 3, width, A_NORMAL, "%-*.*s %5llu %9.3f %7s",
                 name_width, name_width, op_name(op), value.count, value.ns / 1e6, bytes);
    }

    write_at(recent.y + 1, 3, width, A_DIM, "KST | CALL / KERNEL | BYTES / GRID | ms");
    int compact = width < 65;
    slots = (recent.h - 3) / (compact ? 2 : 1);
    count = 0;
    while (count < s->recent_count &&
           (!used_baseline || s->recent[count].seq > baseline->requests)) ++count;
    if (*recent_scroll + slots > count) *recent_scroll = count > slots ? count - slots : 0;
    if (!count) write_at(recent.y + 2, 3, width, A_DIM, "No recent calls.");
    for (int row = 0; row < slots && row + *recent_scroll < count; ++row) {
        const RecentCall *call = &s->recent[row + *recent_scroll];
        time_t seconds = (time_t)(call->start_ns / 1000000000ULL + 9 * 3600);
        struct tm tm;
        char when[20] = "--:--:--", bytes[24] = "-";
        if (gmtime_r(&seconds, &tm))
            snprintf(when, sizeof when, "%02d:%02d:%02d.%03u", tm.tm_hour, tm.tm_min, tm.tm_sec,
                     (unsigned)(call->start_ns / 1000000ULL % 1000));
        if (call->bytes) format_bytes(bytes, sizeof bytes, call->bytes, 7);
        const char *name = call->op == OP_LAUNCH ? call->kernel : op_name(call->op);
        const char *detail = call->op == OP_LAUNCH ? call->grid : bytes;
        int y = recent.y + 2 + row * (compact ? 2 : 1);
        chtype style = color(call->status ? FAILURE : BORDER);
        if (compact) {
            write_at(y, 3, width, style, "%s %s", when, name);
            write_at(y + 1, 3, width, style, "  %s  %.3f ms%s", detail, call->ns / 1e6,
                     call->status ? " !" : "");
        } else {
            int detail_width = 21;
            int call_width = width - 23 - detail_width;
            write_at(y, 3, width, style,
                     "%s %-*.*s %-*.*s %8.3f%s", when, call_width, call_width, name,
                     detail_width, detail_width, detail, call->ns / 1e6, call->status ? " !" : "");
        }
    }
}

static void display_comparison(int row, const char *label, Comparison result, int passed)
{
    Panel panel = {row, 1, 5, COLS - 2};
    draw_panel_border(panel, label);
    int width = panel.w - 4;
    if (!passed || (result.fields & 3) != 3) {
        write_at(row + 1, 3, width, A_DIM, "Local / Remote: N/A");
        write_at(row + 2, 3, width, A_DIM, "Overhead: N/A");
        return;
    }
    write_at(row + 1, 3, width, A_NORMAL, "Local   %9.3f ms", result.local);
    write_at(row + 2, 3, width, A_NORMAL, "Remote  %9.3f ms", result.remote);
    if ((result.fields & 4) && result.local > 0)
        write_at(row + 3, 3, width, A_BOLD, "Overhead  %+.2f%%", result.overhead);
    else
        write_at(row + 3, 3, width, A_DIM, "Overhead: N/A");
}

static void display_benchmark(const Snapshot *s, int bench_only)
{
    int passed = s->bench_valid && strcmp(s->app_result, "PASS") == 0;
    int pair = s->bench_valid ? passed ? SUCCESS : FAILURE : WAITING;
    const char *result = s->bench_valid ? s->app_result : "N/A";
    frame(1, bench_only, benchmark_path(), result, pair);

    int half = (COLS - 4) / 2;
    char pairs[24] = "-";
    if (s->bench_valid && s->runs > 0)
        snprintf(pairs, sizeof pairs, "%d/%d", s->pairs_passed, s->runs);
    card((Panel){4, 1, 3, half}, "VALIDATION", pair, result);
    card((Panel){4, half + 2, 3, COLS - half - 3}, "PASSED PAIRS", BORDER, pairs);
    display_comparison(7, "TOTAL TIME / MEDIAN", s->wall, passed);
    display_comparison(12, "LAUNCH + SYNC / MEDIAN", s->kernel, passed);
}

int main(int argc,char **argv){
    char path[512];
    const char *env=getenv("RCUDA_CLIENT_STATUS");
    int bench_only = argc == 2 && strcmp(argv[1],"--bench")==0;
    if(bench_only) path[0]='\0';
    else if(argc>1 && strspn(argv[1],"0123456789")==strlen(argv[1]))
        snprintf(path,sizeof(path),"/tmp/rcuda-client-%lu-%s.status",
                 (unsigned long)getuid(),argv[1]);
    else if(argc>1)snprintf(path,sizeof(path),"%s",argv[1]);
    else if(env && *env)snprintf(path,sizeof(path),"%s",env);
    else {fprintf(stderr,"Usage: %s <client-PID | status-file | --bench>\n",argv[0]);return 1;}
    setlocale(LC_CTYPE, "");
    initscr();
    cbreak();
    noecho();
    curs_set(0);
    keypad(stdscr, TRUE);
    int rate = 500, paused = 0, calls_view = 0, bench = bench_only;
    int call_scroll = 0, recent_scroll = 0;
    Snapshot live = {0}, result = {0}, baseline = {0};
    timeout(rate);
    theme_init();

    for (;;) {
        theme_erase();
        if (COLS < 40 || LINES < 18) {
            write_at(0, 0, COLS - 1, A_BOLD, "RemoteCUDA / CLIENT");
            write_at(1, 0, COLS - 1, A_NORMAL, "Resize to 40 x 18 or press q.");
        } else if (bench) {
            if (!paused || !result.bench_valid) {
                result = (Snapshot){0};
                load_benchmark(&result);
            }
            display_benchmark(&result, bench_only);
        } else {
            if (!paused) {
                Snapshot update = {0};
                load(path, &update);
                live = update;
            }
            if (calls_view)
                display_calls(&live, &baseline, path, paused, rate, &call_scroll, &recent_scroll);
            else
                display_live(&live, path, rate, paused);
        }
        refresh();
        int key = getch();
        if (key == 'q' || key == 'Q') break;
        if (bench_only) continue;
        if (key == 'b' || key == 'B') bench = !bench;
        if (key == 'd' || key == 'D') {
            if (bench) calls_view = 1;
            else calls_view = !calls_view;
            bench = 0;
        }
        if (key == ' ') paused = !paused;
        if (key == 's' && rate < 4000) rate *= 2;
        if (key == 'f' && rate > 125) rate /= 2;
        if (key == 'c' && !bench) {
            baseline = live;
            call_scroll = recent_scroll = 0;
        }
        if (key == KEY_UP && call_scroll > 0) --call_scroll;
        if (key == KEY_DOWN && call_scroll < RC_CALL_TYPES) ++call_scroll;
        if (key == KEY_LEFT && recent_scroll > 0) --recent_scroll;
        if (key == KEY_RIGHT && recent_scroll < RC_RECENT_CALLS) ++recent_scroll;
        timeout(rate);
    }
    endwin();
    return 0;
}
