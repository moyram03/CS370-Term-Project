/* Needed for localtime_r under -std=c17. */
#define _XOPEN_SOURCE 700

#include "logtime.h"

#include <stdio.h>

int log_timestamp(time_t t, char *buf, size_t size)
{
    if (buf == NULL) {
        return -1;
    }

    struct tm tm;
    if (localtime_r(&t, &tm) == NULL) {
        return -1;
    }

    /* "2026-12-07T18:54:40" is 19 characters. */
    char date_time[32];
    if (strftime(date_time, sizeof date_time, "%Y-%m-%dT%H:%M:%S", &tm) != 19) {
        return -1;
    }

    /* %z gives "-0700"; ISO 8601 wants "-07:00". */
    char zone[16];
    if (strftime(zone, sizeof zone, "%z", &tm) != 5) {
        return -1;
    }

    int n = snprintf(buf, size, "%s%.3s:%.2s", date_time, zone, zone + 3);
    if (n < 0 || (size_t)n >= size) {
        return -1;
    }
    return 0;
}
