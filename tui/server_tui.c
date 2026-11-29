#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "../common/monitor_format.h"
#include "panels.h"

#define MAX_CLIENTS RC_MONITOR_DETAIL_MAX
#define MAX_ROWS (MAX_CLIENTS + 16)
typedef struct {
    unsigned long long id, mem, req, jobs, wait_ns, run_ns;
    unsigned opcode, pid, state;
    unsigned long long quota, allocations, busy_ns;
    double gpu_percent;
} Client;
typedef struct {
    int connected, count, queue_count, rows, max_clients;
    long server_pid;
    unsigned cuda_port, monitor_port;
    unsigned long long sample_ns;
    unsigned long long active, queue[MAX_CLIENTS];
    Client client[MAX_ROWS];
} Snapshot;

static int parse_snapshot(char *buf, Snapshot *result);

static int load(const char *path, Snapshot *result) {
    int fd=socket(AF_UNIX,SOCK_STREAM,0);
    if(fd<0) return -1;
    struct sockaddr_un addr={0};addr.sun_family=AF_UNIX;
    if(strlen(path)>=sizeof(addr.sun_path)){close(fd);return -1;}
    strcpy(addr.sun_path,path);
    if(connect(fd,(struct sockaddr *)&addr,sizeof(addr))!=0){close(fd);return -1;}
    char buf[16384]; size_t len=0;
    for(;;){
        ssize_t n=recv(fd,buf+len,sizeof(buf)-len-1,0);
        if(n<0 && errno==EINTR) continue;
        if(n<=0) break;
        len+=(size_t)n;
        if(len>=sizeof(buf)-1) break;
    }
    close(fd);buf[len]='\0';
    return parse_snapshot(buf, result);
}

static int parse_snapshot(char *buf, Snapshot *result)
{
    if(strncmp(buf,"RCMON1\n",7)!=0) return -1;
    Snapshot s = {.connected = 1};
    int legacy_rows = 0, ended = 0;
    char *save=NULL;
    for(char *line=strtok_r(buf,"\n",&save);line;line=strtok_r(NULL,"\n",&save)){
        if (strcmp(line, "END") == 0) { ended = 1; break; }
        if (sscanf(line, "PORTS %u %u", &s.cuda_port, &s.monitor_port) == 2) continue;
        if (sscanf(line, "CLIENTS %d", &s.count) == 1) continue;
        if (sscanf(line, "SAMPLE %llu %ld %d", &s.sample_ns, &s.server_pid, &s.max_clients) == 3)
            continue;
        if (strncmp(line, "D ", 2) == 0) {
            Client c = {.gpu_percent = -1};
            if (s.rows < MAX_ROWS && sscanf(line,
                    "D %llu %u %u %llu %llu %llu %llu %llu %llu %llu %llu %u",
                    &c.id, &c.pid, &c.state, &c.mem, &c.quota, &c.allocations,
                    &c.jobs, &c.wait_ns, &c.run_ns, &c.busy_ns, &c.req, &c.opcode) == 12)
                s.client[s.rows++] = c;
            continue;
        }
        if(strncmp(line,"C ",2)==0){
            Client c={.gpu_percent = -1};
            if(sscanf(line,"C %llu %llu %llu %llu %llu %llu %u",
                &c.id,&c.mem,&c.req,&c.jobs,&c.wait_ns,&c.run_ns,&c.opcode)==7){
                if (legacy_rows < MAX_CLIENTS) s.client[legacy_rows++] = c;
            }
        } else if(strncmp(line,"ACTIVE ",7)==0){
            sscanf(line,"ACTIVE %llu",&s.active);
        } else if(strncmp(line,"QUEUE ",6)==0){
            char *end=NULL;
            long count=strtol(line+6,&end,10);
            if(count<0) count=0;
            if(count>MAX_CLIENTS) count=MAX_CLIENTS;
            s.queue_count=(int)count;
            for(int i=0;i<s.queue_count;i++){
                s.queue[i]=strtoull(end,&end,10);
            }
        }
    }
    if (!ended) return -1;
    if (!s.sample_ns) s.rows = legacy_rows;
    *result = s;
    return 0;
}

static void measure_gpu(Snapshot *now, const Snapshot *previous)
{
    if (now->server_pid != previous->server_pid || !previous->sample_ns ||
        now->sample_ns <= previous->sample_ns) return;
    unsigned long long elapsed_ns = now->sample_ns - previous->sample_ns;
    for (int i = 0; i < now->rows; ++i) {
        Client *c = &now->client[i];
        if (c->state == RC_STATE_CLOSED) continue;
        for (int j = 0; j < previous->rows; ++j) {
            const Client *old = &previous->client[j];
            if (old->id != c->id || old->state == RC_STATE_CLOSED) continue;
            if (c->busy_ns >= old->busy_ns) {
                unsigned long long busy = c->busy_ns - old->busy_ns;
                c->gpu_percent = busy >= elapsed_ns ? 100.0 : 100.0 * busy / elapsed_ns;
            }
            break;
        }
    }
}
enum { MIN_COLS = 40, MIN_ROWS = 14, HISTORY_LIMIT = 100 };

static void frame(int history, const char *path, const char *status, int state)
{
    chtype title_style = A_BOLD | (color(BANNER));
    chtype selected = A_BOLD | (color(SELECTED));
    theme_erase();
    band(0, 0, COLS, title_style);
    write_at(0, 2, COLS - 4, title_style, "RemoteCUDA  /  SERVER");
    if (status)
        write_at(0, COLS - 11, 9, A_BOLD | color(state), " %-7s ", status);

    write_at(2, 2, 8, history ? A_DIM : selected, "  LIVE  ");
    write_at(2, 11, 11, history ? selected : A_DIM, "  HISTORY  ");
    write_at(2, 25, COLS - 27, A_DIM, "%s", path);

    chtype keys = color(BANNER);
    band(LINES - 1, 0, COLS, keys);
    const char *shortcuts = history ? "[h] Live [Up/Down] Browse [Left/Right] Pan [q] Quit"
                                    : "[h] History [Space] Pause [s/f] Speed [q] Quit";
    write_at(LINES - 1, 2, COLS - 4, keys, "%s", shortcuts);
}

static void show_queue(const Snapshot *snapshot, Panel area)
{
    draw_panel_border(area, "FIFO QUEUE");
    if (!snapshot->connected || !snapshot->queue_count) {
        write_at(area.y + 2, area.x + 2, area.w - 4, A_DIM, "%s",
                 snapshot->connected ? "No jobs waiting" : "Monitor offline");
        return;
    }
    int slots = area.h - 3;
    int shown = snapshot->queue_count < slots ? snapshot->queue_count : slots - 1;
    for (int i = 0; i < shown; ++i)
        write_at(area.y + 2 + i, area.x + 2, area.w - 4, color(WAITING),
                 "%02d   Session #%llu", i + 1, snapshot->queue[i]);
    if (shown < snapshot->queue_count)
        write_at(area.y + 2 + shown, area.x + 2, area.w - 4, A_DIM,
                 "+%d more waiting", snapshot->queue_count - shown);
}

static void display_live(const Snapshot *snapshot, const char *path, int *scroll, int rate, int paused)
{
    int connected = snapshot->connected;
    frame(0, path, connected ? "ONLINE" : "OFFLINE", connected ? SUCCESS : FAILURE);
    char monitor[32] = "Local socket", endpoint[20] = "";
    if (snapshot->monitor_port) snprintf(monitor, sizeof monitor, "127.0.0.1:%u", snapshot->monitor_port);
    if (snapshot->cuda_port) snprintf(endpoint, sizeof endpoint, " | CUDA :%u", snapshot->cuda_port);
    write_at(3, 2, COLS - 4, A_DIM, "%s | %.1fs%s%s", monitor, rate / 1000.0,
             paused ? " PAUSED" : "", endpoint);
    int card_width = (COLS - 6) / 3;
    char clients[24] = "--", waiting[24] = "--", running[32] = "--";
    if (connected) {
        if (snapshot->max_clients)
            snprintf(clients, sizeof clients, "%d/%d", snapshot->count, snapshot->max_clients);
        else
            snprintf(clients, sizeof clients, "%d", snapshot->count);
        snprintf(waiting, sizeof waiting, "%d", snapshot->queue_count);
        if (snapshot->active)
            snprintf(running, sizeof running, "#%llu", snapshot->active);
        else
            strcpy(running, "Idle");
    }
    card((Panel){4, 1, 3, card_width}, "CLIENTS", SUCCESS, clients);
    card((Panel){4, 2 + card_width, 3, card_width}, "WAITING", WAITING, waiting);
    card((Panel){4, 3 + card_width * 2, 3, COLS - 4 - card_width * 2},
         "RUNNING", SUCCESS, running);

    int sidebar = COLS >= 133 ? 25 : 0;
    Panel area = {8, 1, LINES - 10, COLS - 2 - sidebar};
    draw_panel_border(area, "LIVE SESSIONS");
    if (sidebar) {
        show_queue(snapshot, (Panel){area.y, area.x + area.w + 1, area.h, sidebar - 1});
    } else if (connected) {
        char order[sizeof("FIFO order") + MAX_CLIENTS * 23] = "FIFO order";
        size_t length = strlen(order);
        for (int i = 0; i < snapshot->queue_count; ++i)
            length += (size_t)snprintf(order + length, sizeof order - length, "  #%llu", snapshot->queue[i]);
        write_at(7, 3, COLS - 6, snapshot->queue_count ? color(WAITING) : A_DIM, "%s",
                 snapshot->queue_count ? order : "FIFO order  (empty)");
    }
    if (!connected) {
        write_at(area.y + 2, 3, area.w - 4, A_BOLD | color(FAILURE), "Monitor socket disconnected");
        write_at(area.y + 3, 3, area.w - 4, A_DIM, "Match the server's socket path.");
        return;
    }
    int row_width = area.w - 4;
    int wide = row_width >= 102;
    int medium = row_width >= 79;
    band(area.y + 1, area.x + 1, area.w - 2, color(HEADING));
    chtype heading = color(HEADING);
    if (wide)
        write_at(area.y + 1, 3, row_width, heading,
                 "%5s %8s %-6s %-24s %5s %5s %5s %6s %8s %8s  %s",
                 "SID", "PID", "STATE", "GPU MEM (MiB)", "ALLOC", "REQ", "JOBS",
                 "GPU %", "WAIT ms", "RUN ms", "LAST OP");
    else if (medium)
        write_at(area.y + 1, 3, row_width, heading,
                 "%5s %8s %-6s %-17s %5s %5s %5s %5s %7s %7s",
                 "SID", "PID", "STATE", "GPU MEM (MiB)", "ALLOC", "REQ", "JOBS",
                 "GPU%", "WAIT ms", "RUN ms");
    else
        write_at(area.y + 1, 3, row_width, heading,
                 "%5s %-6s %-15s %5s", "SID", "STATE", "MEM MiB", "GPU%");
    if (!snapshot->rows) write_at(area.y + 2, 3, row_width, A_DIM, "No clients connected.");

    int slots = area.h - 3;
    int maximum = snapshot->rows > slots ? snapshot->rows - slots : 0;
    if (*scroll > maximum) *scroll = maximum;
    for (int i = *scroll, row = area.y + 2; i < snapshot->rows && row < area.y + area.h - 1; ++i, ++row) {
        const Client *c = &snapshot->client[i];
        int active = c->id == snapshot->active || c->state == RC_STATE_RUN;
        int queued = c->state == RC_STATE_WAIT;
        for (int j = 0; j < snapshot->queue_count; ++j)
            if (c->id == snapshot->queue[j]) queued = 1;
        int closed = c->state == RC_STATE_CLOSED;
        const char *status = closed ? "CLOSED" : active ? "RUN" : queued ? "WAIT" : "IDLE";
        chtype style = closed ? A_DIM : active ? color(SUCCESS) | A_BOLD : queued ? color(WAITING) : A_NORMAL;

        char pid[16] = "-", gpu[8] = "-", alloc[24] = "-", avg_wait[24] = "-", avg_run[24] = "-";
        char mem[48], bar[7] = "";
        double mib = c->mem / 1048576.0;
        if (c->pid) snprintf(pid, sizeof pid, "%u", c->pid);
        if (c->gpu_percent >= 0) snprintf(gpu, sizeof gpu, "%.0f%%", c->gpu_percent);
        if (snapshot->sample_ns) snprintf(alloc, sizeof alloc, "%llu", c->allocations);
        if (c->jobs) {
            snprintf(avg_wait, sizeof avg_wait, "%.2f", c->wait_ns / 1e6 / c->jobs);
            snprintf(avg_run, sizeof avg_run, "%.2f", c->run_ns / 1e6 / c->jobs);
        }
        if (c->quota) {
            double share = (double)c->mem / c->quota;
            snprintf(mem, sizeof mem, "%.1f/%.0f %u%%", mib, c->quota / 1048576.0,
                     (unsigned)(share * 100.0 > 100.0 ? 100.0 : share * 100.0));
            if (wide) {
                int filled = share >= 1.0 ? 4 : (int)(4 * share);
                if (c->mem && !filled) filled = 1;
                strcpy(bar, "[....]");
                for (int cell = 0; cell < filled; ++cell) bar[cell + 1] = '#';
            }
        } else {
            snprintf(mem, sizeof mem, "%.1f/-", mib);
        }
        if (wide)
            write_at(row, 3, row_width, style,
                     "%5llu %8s %-6s %-17s %-6s %5s %5llu %5llu %6s %8s %8s  %s",
                     c->id, pid, status, mem, bar, alloc, c->req, c->jobs, gpu,
                     avg_wait, avg_run, rc_operation_name(c->opcode));
        else if (medium)
            write_at(row, 3, row_width, style,
                     "%5llu %8s %-6s %-17s %5s %5llu %5llu %5s %7s %7s",
                     c->id, pid, status, mem, alloc, c->req, c->jobs, gpu, avg_wait, avg_run);
        else
            write_at(row, 3, row_width, style, "%5llu %-6s %-15.15s %5s",
                     c->id, status, mem, gpu);
    }
    write_at(area.y + area.h - 1, 3, row_width, A_DIM,
             medium ? " GPU %%: scheduler time | WAIT/RUN: averages | CLOSED: peak memory/allocs "
                    : " GPU %%: scheduler time ");
}

static void format_history_time(const char *utc, char *text, size_t size)
{
    struct tm utc_time = {0}, kst_time;
    int milliseconds, parsed = 0;
    if (sscanf(utc, "%4d-%2d-%2dT%2d:%2d:%2d.%3dZ%n",
               &utc_time.tm_year, &utc_time.tm_mon, &utc_time.tm_mday,
               &utc_time.tm_hour, &utc_time.tm_min, &utc_time.tm_sec,
               &milliseconds, &parsed) == 7 && parsed == 24 && utc[parsed] == '\0') {
        utc_time.tm_year -= 1900;
        utc_time.tm_mon -= 1;

        /* KST is UTC+09:00 even if the machine uses a different time zone. */
        time_t shifted = timegm(&utc_time) + 9 * 60 * 60;
        if (gmtime_r(&shifted, &kst_time) &&
            strftime(text, size, "%Y-%m-%d %H:%M:%S", &kst_time) != 0)
            return;
    }
    snprintf(text, size, "%s", "Unknown time");
}

static void show_event(int row, int width, const char *record, size_t offset)
{
    char time[32], event[16], text[512];
    unsigned long long session;
    long pid;
    int detail = 0;
    if (sscanf(record, "%31s %15s sid=%llu server_pid=%ld %n",
               time, event, &session, &pid, &detail) != 4 || !detail) {
        if (offset < strlen(record))
            write_at(row, 3, width, A_NORMAL, "%s", record + offset);
        return;
    }

    char timestamp[sizeof "0000-00-00 00:00:00"];
    format_history_time(time, timestamp, sizeof timestamp);
    const char *label = event;
    const char *data = record + detail;
    int shade = 0;
    char op[32], job[352];
    int status, timing = 0;
    if (strcmp(event, "CONNECT") == 0) {
        shade = SUCCESS;
    } else if (strcmp(event, "DISCONNECT") == 0) {
        shade = WAITING;
    } else if (strcmp(event, "JOB") == 0 &&
               sscanf(data, "op=%31s status=%d %n", op, &status, &timing) == 2 && timing) {
        label = status == 0 ? "JOB OK" : "JOB ERROR";
        shade = status == 0 ? 0 : FAILURE;
        snprintf(job, sizeof job, "%s  status=%d  %s", op, status, data + timing);
        data = job;
    }
    snprintf(text, sizeof text, "%-19s %-10s #%-6llu  %s  pid=%ld",
             timestamp, label, session, data, pid);
    if (offset < strlen(text))
        write_at(row, 3, width, shade ? A_BOLD | color(shade) : A_NORMAL, "%s", text + offset);
}

static void display_history(const char *path, size_t offset, int *scroll)
{
    frame(1, path, NULL, 0);
    Panel area = {4, 1, LINES - 6, COLS - 2};
    int width = area.w - 4;
    draw_panel_border(area, "EVENT LOG");
    band(area.y + 1, 2, area.w - 2, color(HEADING));
    write_at(area.y + 1, 3, width, color(HEADING),
             "%-19s %-10s %-7s  %s", "KST DATE / TIME", "EVENT", "SESSION", "DETAILS");

    FILE *file = fopen(path, "r");
    if (!file) {
        write_at(area.y + 2, 3, width, color(WAITING), "Cannot open log: %s", strerror(errno));
        return;
    }

    char buffer[40960];
    size_t length = 0;
    long end = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
    long start = end > (long)sizeof buffer ? end - (long)sizeof buffer : 0;
    int failed = end < 0 || fseek(file, start, SEEK_SET) != 0;
    if (!failed)
        length = fread(buffer, 1, (size_t)(end - start), file);
    failed = failed || ferror(file);
    fclose(file);
    if (failed) {
        write_at(area.y + 2, 3, width, color(WAITING), "Cannot read log file.");
        return;
    }

    size_t first = 0;
    if (start > 0) {
        while (first < length && buffer[first] != '\n') ++first;
        if (first < length) ++first;
    }
    /* Ignore a partial record while the server is still writing it. */
    while (length > first && buffer[length - 1] != '\n') --length;
    const char *events[HISTORY_LIMIT];
    int count = 0;
    while (length > first && count < HISTORY_LIMIT) {
        size_t line_end = --length;
        while (length > first && buffer[length - 1] != '\n') --length;
        buffer[line_end] = '\0';
        if (line_end > length) events[count++] = buffer + length;
    }
    if (!count) {
        write_at(area.y + 2, 3, width, A_DIM, "No events recorded yet.");
        *scroll = 0;
        return;
    }
    int visible = area.h - 3;
    int maximum = count > visible ? count - visible : 0;
    if (*scroll > maximum) *scroll = maximum;
    int last = *scroll + visible < count ? *scroll + visible : count;
    for (int i = *scroll; i < last; ++i)
        show_event(area.y + 2 + i - *scroll, width, events[i], offset);
    write_at(area.y + area.h - 1, area.x + 2, width, A_BOLD | color(BORDER),
             " %d-%d of %d  |  latest first ", *scroll + 1, last, count);
}

int main(int argc, char **argv)
{
    char default_path[120];
    snprintf(default_path, sizeof default_path, "/tmp/rcuda-monitor-%lu.sock", (unsigned long)getuid());
    const char *env = getenv("RCUDA_MONITOR_SOCK");
    const char *path = argc > 1 ? argv[1] : (env && *env ? env : default_path);
    const char *log_path = getenv("RCUDA_SERVER_LOG");
    if (!log_path || !*log_path) log_path = RC_DEFAULT_SERVER_LOG;

    setlocale(LC_CTYPE, "");
    initscr();
    cbreak();
    noecho();
    curs_set(0);
    keypad(stdscr, TRUE);
    int rate = 500, paused = 0;
    timeout(rate);
    theme_init();

    int history = 0, live_scroll = 0, history_scroll = 0;
    size_t offset = 0;
    Snapshot previous = {0};
    for (;;) {
        int *scroll = history ? &history_scroll : &live_scroll;
        if (COLS < MIN_COLS || LINES < MIN_ROWS) {
            theme_erase();
            write_at(0, 0, COLS - 1, A_BOLD, "RemoteCUDA / SERVER");
            write_at(1, 0, COLS - 1, A_NORMAL, "Resize to 40 x 14 or press q.");
        } else if (history) {
            display_history(log_path, offset, scroll);
        } else {
            if (!paused) {
                Snapshot snapshot = {0};
                load(path, &snapshot);
                measure_gpu(&snapshot, &previous);
                previous = snapshot;
            }
            display_live(&previous, path, scroll, rate, paused);
        }
        refresh();
        int key = getch();
        if (key == 'q' || key == 'Q') break;
        if (key == ' ') paused = !paused;
        if (key == 's' && rate < 4000) rate *= 2;
        if (key == 'f' && rate > 125) rate /= 2;
        timeout(rate);
        if (key == 'h' || key == 'H') {
            history = !history;
            if (!paused) previous = (Snapshot){0};
        }
        if (key == KEY_UP && *scroll > 0) --*scroll;
        if (key == KEY_DOWN && *scroll < HISTORY_LIMIT) ++*scroll;
        if (history && key == KEY_LEFT && offset >= 16) offset -= 16;
        if (history && key == KEY_RIGHT && offset < 128) offset += 16;
    }
    endwin();
    return 0;
}
