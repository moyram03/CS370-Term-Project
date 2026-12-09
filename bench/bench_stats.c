#include "bench_stats.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a;
    uint64_t y = *(const uint64_t *)b;
    if (x < y) {
        return -1;
    }
    if (x > y) {
        return 1;
    }
    return 0;
}

size_t stats_rank(size_t n, unsigned pct)
{
    if (n == 0 || pct == 0 || pct > 100) {
        return 0;
    }
    /*
     * ceil(pct * n / 100) without computing pct * n, which overflows once
     * n > SIZE_MAX / 100. Write n = 100*q + r (0 <= r < 100). Then
     * pct*n/100 = pct*q + pct*r/100, and since pct*q is a whole number,
     * ceil(pct*n/100) = pct*q + ceil(pct*r/100).
     *   pct*q <= 100*q <= n, so it fits in size_t;
     *   pct*r <= 100*99, so it is small;
     *   the sum is at most n, so it fits as well.
     */
    size_t q = n / 100;
    size_t r = n % 100;
    return (size_t)pct * q + ((size_t)pct * r + 99) / 100;
}

uint64_t stats_nearest_rank(const uint64_t *sorted, size_t n, unsigned pct)
{
    size_t rank = stats_rank(n, pct);
    if (rank == 0) {
        return 0;
    }
    return sorted[rank - 1];
}

int stats_compute(const uint64_t *ns, size_t n, stats_t *out)
{
    memset(out, 0, sizeof *out);
    if (n == 0) {
        return 0;
    }

    /* n * sizeof(uint64_t) must not wrap around, or malloc would return a
     * too-small buffer and the memcpy below would overrun it. */
    if (n > SIZE_MAX / sizeof(uint64_t)) {
        errno = EOVERFLOW;
        return -1;
    }

    uint64_t *sorted = malloc(n * sizeof *sorted);
    if (sorted == NULL) {
        errno = ENOMEM;
        return -1;
    }
    memcpy(sorted, ns, n * sizeof *sorted);
    qsort(sorted, n, sizeof *sorted, cmp_u64);

    double sum = 0.0;
    for (size_t i = 0; i < n; i++) {
        sum += (double)sorted[i];
    }

    out->n = n;
    out->min = sorted[0];
    out->max = sorted[n - 1];
    out->median = stats_nearest_rank(sorted, n, 50);
    out->p95 = stats_nearest_rank(sorted, n, 95);
    out->p99 = stats_nearest_rank(sorted, n, 99);
    out->mean = sum / (double)n;

    free(sorted);
    return 0;
}

void stats_print_header(FILE *f)
{
    fprintf(f, "%-28s %7s %10s %10s %10s %10s %10s %10s\n",
            "operation (us)", "n", "min", "median", "mean", "p95", "p99", "max");
}

void stats_print_row(FILE *f, const char *label, const stats_t *st)
{
    fprintf(f, "%-28s %7zu %10.1f %10.1f %10.1f %10.1f %10.1f %10.1f\n",
            label, st->n,
            (double)st->min / 1000.0,
            (double)st->median / 1000.0,
            st->mean / 1000.0,
            (double)st->p95 / 1000.0,
            (double)st->p99 / 1000.0,
            (double)st->max / 1000.0);
}
