#ifndef RC_PROCESS_IDENTITY_H
#define RC_PROCESS_IDENTITY_H

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 1: live process, 0: gone, -1: identity could not be read. */
static inline int rc_process_identity(long pid, unsigned long long *started)
{
    if (pid <= 0) return -1;
    char path[64], line[4096];
    snprintf(path, sizeof path, "/proc/%ld/stat", pid);
    FILE *file = fopen(path, "r");
    if (!file) return errno == ENOENT || errno == ESRCH ? 0 : -1;
    int complete = fgets(line, sizeof line, file) != NULL;
    fclose(file);
    if (!complete) return -1;

    /* The parenthesized command name can contain spaces and closing parentheses. */
    char *close = strrchr(line, ')');
    if (!close) return -1;
    char *save = NULL;
    char *field = strtok_r(close + 1, " \n", &save);
    if (!field) return -1;
    if (*field == 'Z' || *field == 'X') return 0;
    /* State is field 3. Start time is field 22. */
    for (int number = 3; field && number < 22; ++number)
        field = strtok_r(NULL, " \n", &save);
    if (!field) return -1;
    char *end;
    errno = 0;
    unsigned long long value = strtoull(field, &end, 10);
    if (errno || *end || end == field) return -1;
    *started = value;
    return 1;
}

#endif
