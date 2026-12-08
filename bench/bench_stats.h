#ifndef BENCH_STATS_H
#define BENCH_STATS_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/*
 * Summary statistics for the storage benchmark. Timings are collected in
 * nanoseconds (uint64_t) and printed in microseconds.
 *
 * Percentiles use the nearest-rank method: the p-th percentile of n sorted
 * values is the value at 1-based rank ceil(p * n / 100). So for the values
 * 1..100 the median is 50, p95 is 95, and p99 is 99, and every percentile
 * is one of the measured values (no interpolation).
 */

typedef struct {
    size_t   n;       /* number of values; 0 means everything else is 0 */
    uint64_t min;
    uint64_t max;
    uint64_t median;  /* nearest-rank 50th percentile */
    uint64_t p95;
    uint64_t p99;
    double   mean;
} stats_t;

/*
 * The 1-based nearest rank ceil(pct * n / 100), for pct in 1..100. Exact
 * for every n up to SIZE_MAX (it never computes pct * n, which could
 * overflow). The result is between 1 and n. Returns 0 if n is 0 or pct is
 * out of range.
 */
size_t stats_rank(size_t n, unsigned pct);

/*
 * Nearest-rank percentile of `sorted` (ascending, n > 0), for pct in 1..100.
 * Returns 0 if n is 0 or pct is out of range.
 */
uint64_t stats_nearest_rank(const uint64_t *sorted, size_t n, unsigned pct);

/*
 * Fill `out` with the statistics of the n values in `ns`. Works on a sorted
 * copy, so the caller's array is left in its original order. n may be 0.
 * Returns 0, or -1 with `out` zeroed and errno set:
 *   EOVERFLOW  n * sizeof(uint64_t) does not fit in size_t (nothing is
 *              allocated and `ns` is not read)
 *   ENOMEM     the copy could not be allocated
 */
int stats_compute(const uint64_t *ns, size_t n, stats_t *out);

/* Print the column header that matches stats_print_row(). */
void stats_print_header(FILE *f);

/* Print one row: label, n, then min/median/mean/p95/p99/max in microseconds. */
void stats_print_row(FILE *f, const char *label, const stats_t *st);

#endif /* BENCH_STATS_H */
