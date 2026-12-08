#ifndef LOGTIME_H
#define LOGTIME_H

#include <stddef.h>
#include <time.h>

/*
 * Timestamps for log lines, shared by the processes so their logs line up:
 * local time in ISO 8601 with the UTC offset, for example
 * 2026-12-07T18:54:40-07:00.
 */

/* Room for the longest timestamp (25 characters) and its NUL. */
#define LOG_TIMESTAMP_SIZE 32

/*
 * Write the local time of `t` to `buf`, which has room for `size` bytes
 * (use LOG_TIMESTAMP_SIZE). Returns 0 on success, or -1 if `buf` is NULL,
 * the time cannot be converted, or the result does not fit in `size`.
 */
int log_timestamp(time_t t, char *buf, size_t size);

#endif /* LOGTIME_H */
