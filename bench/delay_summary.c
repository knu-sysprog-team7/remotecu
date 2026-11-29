#define _XOPEN_SOURCE_EXTENDED 1
#define _POSIX_C_SOURCE 200809L
#include <locale.h>
#include "../tui/theme.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    double total, launch;
} Sample;

typedef struct {
    size_t runs, passed;
    double total, launch;
    const char *error;
} Condition;

static double read_ms(const char *text)
{
    char *end;
    errno = 0;
    double value = strtod(text, &end);
    return !errno && end != text && !*end && isfinite(value) && value >= 0 ? value : -1;
}

static int compare_total(const void *left, const void *right)
{
    double a = ((const Sample *)left)->total, b = ((const Sample *)right)->total;
    return (a > b) - (a < b);
}

static int compare_launch(const void *left, const void *right)
{
    double a = ((const Sample *)left)->launch, b = ((const Sample *)right)->launch;
    return (a > b) - (a < b);
}

static char *split_field(char *field)
{
    char *comma = strchr(field, ',');
    if (!comma) return NULL;
    *comma = '\0';
    return comma + 1;
}

static Condition read_condition(const char *path)
{
    Condition result = {.total = -1, .launch = -1};
    FILE *file = fopen(path, "r");
    if (!file) {
        result.error = errno == ENOENT ? "CSV is missing." : "CSV cannot be opened.";
        return result;
    }

    Sample *samples = NULL;
    size_t capacity = 0, kernel_runs = 0;
    char line[256];
    if (!fgets(line, sizeof line, file)) {
        result.error = "CSV is empty.";
    } else {
        line[strcspn(line, "\r\n")] = '\0';
        if (strcmp(line, "run,mode,result,total_ms,kernel_window_ms") != 0)
            result.error = "Unexpected CSV header.";
    }

    size_t local_rows = 0;
    while (!result.error && fgets(line, sizeof line, file)) {
        line[strcspn(line, "\r\n")] = '\0';
        char *mode = split_field(line);
        char *status = mode ? split_field(mode) : NULL;
        char *total = status ? split_field(status) : NULL;
        char *launch = total ? split_field(total) : NULL;
        if (!launch || strchr(launch, ',') ||
            (strcmp(status, "PASS") != 0 && strcmp(status, "FAIL") != 0)) {
            result.error = "Malformed CSV row.";
            break;
        }
        if (strcmp(mode, "local") == 0) {
            ++local_rows;
            continue;
        }
        if (strcmp(mode, "remote") != 0) {
            result.error = "Unknown execution mode.";
            break;
        }

        ++result.runs;
        if (strcmp(status, "PASS") != 0) continue;
        double total_ms = read_ms(total), launch_ms = read_ms(launch);
        if (total_ms < 0 || (*launch && launch_ms < 0)) {
            result.error = "Invalid time in a PASS row.";
            break;
        }
        if (result.passed == capacity) {
            capacity += 32;
            Sample *more = realloc(samples, capacity * sizeof *samples);
            if (!more) {
                result.error = "Out of memory.";
                break;
            }
            samples = more;
        }
        samples[result.passed++] = (Sample){total_ms, launch_ms};
        if (launch_ms >= 0) ++kernel_runs;
    }
    if (ferror(file)) result.error = "CSV read failed.";
    fclose(file);

    if (!result.error && local_rows != result.runs) result.error = "Incomplete local/remote pair.";
    if (!result.error && result.runs == 0) result.error = "No remote results yet.";
    if (!result.error && result.passed != result.runs) result.error = "Remote validation failed.";
    if (!result.error) {
        size_t lo = (result.runs - 1) / 2, hi = result.runs / 2;
        qsort(samples, result.runs, sizeof *samples, compare_total);
        result.total = samples[lo].total / 2 + samples[hi].total / 2;
        if (kernel_runs == result.runs) {
            qsort(samples, result.runs, sizeof *samples, compare_launch);
            result.launch = samples[lo].launch / 2 + samples[hi].launch / 2;
        }
    }
    free(samples);
    return result;
}

static const char *const labels[] = {"0 us", "100 us", "1000 us"};
enum { DELAY_SOFT_AMBER = THEME_SELECTED + 1 };
static chtype soft_amber;

static double metric(Condition result, int launch)
{
    return launch ? result.launch : result.total;
}

static void format_ms(char *text, size_t size, double value)
{
    if (value < 0) snprintf(text, size, "N/A");
    else snprintf(text, size, "%.3f", value);
}

static void draw(const Condition results[3], int launch)
{
    theme_erase();
    if (LINES < 18 || COLS < 55) {
        mvprintw(1, 2, "Resize to 55 x 18. [q] Quit");
        refresh();
        return;
    }
    attron(theme_style(THEME_BAR) | A_BOLD);
    mvhline(0, 0, ' ', COLS);
    mvprintw(0, 2, "RemoteCUDA  /  REQUEST DELAY COMPARISON");
    attroff(theme_style(THEME_BAR) | A_BOLD);
    mvprintw(2, 2, "Remote medians (ms)  |  Baseline: 0 us through proxy");
    mvhline(3, 2, ACS_HLINE, COLS - 4);
    mvprintw(4, 2, "%-9s %8s %10s %10s %10s",
             "Delay", "Pass", "Total", "Launch", "vs 0 us");

    double baseline = metric(results[0], launch);
    double maximum = 0;
    for (int i = 0; i < 3; ++i) {
        const Condition *r = results + i;
        double value = metric(*r, launch);
        if (value > maximum) maximum = value;
        char pass[40], total[24], kernel[24], change[24] = "N/A";
        snprintf(pass, sizeof pass, "%zu/%zu", r->passed, r->runs);
        format_ms(total, sizeof total, r->total);
        format_ms(kernel, sizeof kernel, r->launch);
        if (value >= 0 && baseline > 0) {
            double percent = (value / baseline - 1) * 100;
            if (isfinite(percent)) snprintf(change, sizeof change, "%+.1f%%", percent);
        }
        if (r->error) attron(theme_style(THEME_ACCENT) | A_BOLD);
        mvprintw(5 + i, 2, "%-9s %8.8s %10.10s %10.10s %10.10s",
                 labels[i], pass, total, kernel, change);
        if (r->error) attroff(theme_style(i == 0 ? THEME_HEADER : THEME_SELECTED));
    }
    mvhline(8, 2, ACS_HLINE, COLS - 4);
    mvprintw(9, 2, "Chart: %s", launch ? "Kernel launch + synchronization" : "Total execution time");
    int room = COLS > 94 ? 64 : COLS - 23;
    for (int i = 0; i < 3; ++i) {
        double value = metric(results[i], launch);
        mvprintw(10 + i, 2, "%-8s", labels[i]);
        if (value >= 0) {
            int filled = maximum > 0 ? (int)(value / maximum * room + 0.5) : 0;
            if (value > 0 && filled == 0) filled = 1;
            if (filled > 0) {
    chtype bar_style = theme_style(i == 0 ? THEME_HEADER : THEME_SELECTED);
if (i == 1 && soft_amber)
    bar_style = soft_amber;
    attron(bar_style);
    mvhline(10 + i, 12, ' ', filled);
    attroff(bar_style);
}
            mvprintw(10 + i, 13 + filled, "%.3f", value);
        } else mvprintw(10 + i, 12, "N/A");
    }

    for (int i = 0; i < 3; ++i) {
        if (results[i].error)
            mvprintw(14 + i, 2, "%s  %s", labels[i], results[i].error);
    }
    mvaddnstr(LINES - 1, 2, "[t] Total  [k] Launch  [r] Reload CSV  [q] Quit", COLS - 3);
    refresh();
}

int main(int argc, char **argv)
{
    const char *paths[] = {"bench/proxy-0us.csv", "bench/proxy-100us.csv", "bench/proxy-1000us.csv"};
    if (argc != 1 && argc != 4) {
        fprintf(stderr, "Usage: %s [0us.csv 100us.csv 1000us.csv]\n", argv[0]);
        return 2;
    }
    if (argc == 4)
        for (int i = 0; i < 3; ++i) paths[i] = argv[i + 1];

    Condition results[3];
    for (int i = 0; i < 3; ++i) results[i] = read_condition(paths[i]);
    setlocale(LC_CTYPE, "");
    initscr();
    cbreak();
    noecho();
    curs_set(0);
    keypad(stdscr, TRUE);
        theme_init();
    if (theme_colors && COLORS >= 256 &&
    init_pair(DELAY_SOFT_AMBER, 235, 179) == OK) {
    soft_amber = COLOR_PAIR(DELAY_SOFT_AMBER);
}

    int launch = 0;
    for (;;) {
        draw(results, launch);
        int key = getch();
        if (key == 'q' || key == 'Q') break;
        if (key == 't' || key == 'T') launch = 0;
        if (key == 'k' || key == 'K') launch = 1;
        if (key == 'r' || key == 'R')
            for (int i = 0; i < 3; ++i) results[i] = read_condition(paths[i]);
    }
    endwin();
    return 0;
}
