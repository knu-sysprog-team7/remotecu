#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    double wall_ms;
    double kernel_ms;
    int passed;
} Sample;

typedef struct {
    Sample local, remote;
} Pair;

typedef struct {
    double local, remote;
    int measured;
} Comparison;

static double milliseconds(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return -1.0;
    return (double)now.tv_sec * 1000.0 + (double)now.tv_nsec / 1e6;
}

static void launch(char **program, int remote, int output)
{
    if (dup2(output, STDOUT_FILENO) < 0 || dup2(output, STDERR_FILENO) < 0) _exit(126);
    if (output != STDOUT_FILENO && output != STDERR_FILENO) close(output);
    if (remote) {
        const char *preload = getenv("RCUDA_PRELOAD");
        if (!preload || !*preload) preload = "./libremotecuda.so";
        if (setenv("LD_PRELOAD", preload, 1) != 0 ||
            setenv("CUDA_VISIBLE_DEVICES", "", 1) != 0) _exit(126);
    } else if (unsetenv("LD_PRELOAD") != 0) {
        _exit(126);
    }
    execvp(program[0], program);
    perror(program[0]);
    _exit(127);
}

static int run(char **program, int remote, Sample *sample)
{
    *sample = (Sample){.wall_ms = -1, .kernel_ms = -1};
    int ends[2];
    if (pipe(ends) != 0) return -1;
    FILE *output = fdopen(ends[0], "r");
    if (!output) {
        close(ends[0]);
        close(ends[1]);
        return -1;
    }
    double start = milliseconds();
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        close(ends[0]);
        launch(program, remote, ends[1]);
    }
    close(ends[1]);
    if (pid < 0) {
        fclose(output);
        return -1;
    }

    char *line = NULL;
    size_t capacity = 0;
    int saw_pass = 0, saw_fail = 0;
    while (getline(&line, &capacity, output) >= 0) {
        if (strstr(line, "PASS:")) saw_pass = 1;
        if (strstr(line, "FAIL:")) saw_fail = 1;
        double kernel;
        if (sscanf(line, "GPU kernel: elapsed time = %lf", &kernel) == 1 &&
            isfinite(kernel) && kernel >= 0) sample->kernel_ms = kernel;
        fputs(line, stdout);
    }
    int read_error = ferror(output);
    free(line);
    fclose(output);

    int status;
    pid_t finished;
    do {
        finished = waitpid(pid, &status, 0);
    } while (finished < 0 && errno == EINTR);
    double end = milliseconds();
    if (read_error || finished < 0 || start < 0 || end < start) return -1;
    sample->wall_ms = end - start;
    sample->passed = WIFEXITED(status) && WEXITSTATUS(status) == 0 && saw_pass && !saw_fail;
    return 0;
}

static int compare_values(const void *left, const void *right)
{
    double a = *(const double *)left, b = *(const double *)right;
    return (a > b) - (a < b);
}

static double median(double *values, size_t count)
{
    qsort(values, count, sizeof *values, compare_values);
    size_t mid = count / 2;
    return count % 2 ? values[mid] : (values[mid - 1] + values[mid]) / 2;
}

static Comparison summarize(const Pair *pairs, size_t count, double *values, int kernel)
{
    double *local = values, *remote = values + count;
    for (size_t i = 0; i < count; ++i) {
        local[i] = kernel ? pairs[i].local.kernel_ms : pairs[i].local.wall_ms;
        remote[i] = kernel ? pairs[i].remote.kernel_ms : pairs[i].remote.wall_ms;
        if (local[i] < 0 || remote[i] < 0) return (Comparison){0};
    }
    return (Comparison){median(local, count), median(remote, count), 1};
}

static double overhead(Comparison result)
{
    return (result.remote / result.local - 1) * 100;
}

static const char *pass_label(int passed)
{
    return passed ? "PASS" : "FAIL";
}

static void csv_number(FILE *csv, double value)
{
    if (value >= 0) fprintf(csv, "%.6f", value);
}

static void csv_row(FILE *csv, int number, const char *mode, Sample sample)
{
    fprintf(csv, "%d,%s,%s,", number, mode, pass_label(sample.passed));
    csv_number(csv, sample.wall_ms);
    fputc(',', csv);
    csv_number(csv, sample.kernel_ms);
    fputc('\n', csv);
}

static void write_comparison(FILE *file, const char *prefix, Comparison comparison)
{
    if (!comparison.measured) return;
    fprintf(file, "%sLOCAL_MS %.6f\n%sREMOTE_MS %.6f\n",
            prefix, comparison.local, prefix, comparison.remote);
    if (comparison.local > 0)
        fprintf(file, "%sOVERHEAD_PCT %.6f\n", prefix, overhead(comparison));
}

static int write_result(const char *path, int runs, int passed, Comparison wall, Comparison kernel)
{
    size_t size = strlen(path) + sizeof ".tmpXXXXXX";
    char *temporary = malloc(size);
    if (!temporary) return -1;
    snprintf(temporary, size, "%s.tmpXXXXXX", path);
    int fd = mkstemp(temporary);
    int result = -1;
    if (fd >= 0) {
        FILE *file = fdopen(fd, "w");
        if (file) {
            fprintf(file, "RCBENCH1\nAPP_RESULT %s\nRUNS %d\nPAIRS_PASSED %d\n",
                    pass_label(passed == runs), runs, passed);
            write_comparison(file, "", wall);
            write_comparison(file, "KERNEL_", kernel);
            fputs("END\n", file);
            int failed = ferror(file);
            if (fclose(file) == 0 && !failed) result = rename(temporary, path);
        } else {
            close(fd);
        }
        if (result != 0) unlink(temporary);
    }
    free(temporary);
    return result;
}

static void print_comparison(const char *label, Comparison comparison)
{
    printf("%s: ", label);
    if (!comparison.measured) {
        puts("N/A");
        return;
    }
    printf("local %.3f ms | remote %.3f ms | overhead ", comparison.local, comparison.remote);
    if (comparison.local > 0) printf("%+.2f%%\n", overhead(comparison));
    else puts("N/A");
}

static void usage(const char *name)
{
    fprintf(stderr, "Usage: %s [--runs N] [--csv PATH] ./vecadd [args...]\n", name);
}

int main(int argc, char **argv)
{
    int runs = 1, arg = 1;
    const char *csv_path = NULL;
    while (arg < argc && strncmp(argv[arg], "--", 2) == 0) {
        if (strcmp(argv[arg], "--help") == 0) {
            usage(argv[0]);
            return 0;
        }
        if (strcmp(argv[arg], "--runs") == 0 && arg + 1 < argc) {
            char *end;
            errno = 0;
            long number = strtol(argv[arg + 1], &end, 10);
            if (errno || *end || number < 1 || number > INT_MAX) {
                usage(argv[0]);
                return 2;
            }
            runs = (int)number;
        } else if (strcmp(argv[arg], "--csv") == 0 && arg + 1 < argc) {
            csv_path = argv[arg + 1];
        } else {
            usage(argv[0]);
            return 2;
        }
        arg += 2;
    }
    if (arg == argc) {
        usage(argv[0]);
        return 2;
    }

    const char *status_path = getenv("RCUDA_BENCH_RESULT");
    if (!status_path || !*status_path) status_path = "bench/last-result.status";
    if (csv_path && strcmp(csv_path, status_path) == 0) {
        fputs("CSV and TUI status must have different paths.\n", stderr);
        return 2;
    }
    Pair *pairs = calloc((size_t)runs, sizeof *pairs);
    double *values = calloc((size_t)runs, 2 * sizeof *values);
    if (!pairs || !values) {
        perror("benchmark samples");
        free(pairs);
        free(values);
        return 1;
    }
    FILE *csv = csv_path ? fopen(csv_path, "w") : NULL;
    if (csv_path && !csv) {
        perror(csv_path);
        free(pairs);
        free(values);
        return 1;
    }
    if (csv) fputs("run,mode,result,total_ms,kernel_window_ms\n", csv);

    int passed = 0;
    for (int i = 0; i < runs; ++i) {
        Pair *pair = pairs + i;
        printf("\n=== %d/%d LOCAL ===\n", i + 1, runs);
        if (run(argv + arg, 0, &pair->local) != 0) perror("local run");
        printf("\n=== %d/%d REMOTE ===\n", i + 1, runs);
        if (run(argv + arg, 1, &pair->remote) != 0) perror("remote run");
        if (pair->local.passed && pair->remote.passed) ++passed;
        if (csv) {
            csv_row(csv, i + 1, "local", pair->local);
            csv_row(csv, i + 1, "remote", pair->remote);
        }
    }

    Comparison wall = {0}, kernel = {0};
    if (passed == runs) {
        wall = summarize(pairs, (size_t)runs, values, 0);
        kernel = summarize(pairs, (size_t)runs, values, 1);
    }
    printf("\nRESULT: %s | %d/%d local-remote pairs passed\n", pass_label(passed == runs), passed, runs);
    print_comparison("Total time median", wall);
    print_comparison("Kernel launch + synchronization median", kernel);

    int io_failed = 0;
    if (csv && fclose(csv) != 0) {
        perror(csv_path);
        io_failed = 1;
    }
    if (write_result(status_path, runs, passed, wall, kernel) != 0) {
        fprintf(stderr, "Could not save TUI result to %s\n", status_path);
        io_failed = 1;
    }
    free(pairs);
    free(values);
    return passed == runs && !io_failed ? 0 : 1;
}
