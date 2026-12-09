#include "../bench/bench_stats.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

/*
 * Tests for the benchmark's statistics helper. CHECK() reports a failure
 * and keeps going; exit status is 0 only if every check passed.
 */

static int failures;
static int checks;

#define CHECK(cond)                                                       \
    do {                                                                  \
        checks++;                                                         \
        if (!(cond)) {                                                    \
            fprintf(stderr, "  %s:%d: CHECK failed: %s\n",                \
                    __FILE__, __LINE__, #cond);                           \
            failures++;                                                   \
        }                                                                 \
    } while (0)

static void test_one_to_hundred(void)
{
    uint64_t v[100];
    for (int i = 0; i < 100; i++) {
        v[i] = (uint64_t)(i + 1);
    }
    stats_t st;
    CHECK(stats_compute(v, 100, &st) == 0);
    CHECK(st.n == 100);
    CHECK(st.min == 1);
    CHECK(st.max == 100);
    CHECK(st.median == 50);
    CHECK(st.p95 == 95);
    CHECK(st.p99 == 99);
    CHECK(st.mean == 50.5);
}

static void test_single_value(void)
{
    uint64_t v[1] = { 4242 };
    stats_t st;
    CHECK(stats_compute(v, 1, &st) == 0);
    CHECK(st.n == 1);
    CHECK(st.min == 4242);
    CHECK(st.max == 4242);
    CHECK(st.median == 4242);
    CHECK(st.p95 == 4242);
    CHECK(st.p99 == 4242);
    CHECK(st.mean == 4242.0);
}

/* Unsorted input gives the same answer, and the caller's array is untouched. */
static void test_unsorted_input_left_alone(void)
{
    uint64_t v[10] = { 70, 10, 100, 40, 20, 90, 30, 60, 50, 80 };
    uint64_t copy[10];
    memcpy(copy, v, sizeof v);

    stats_t st;
    CHECK(stats_compute(v, 10, &st) == 0);
    CHECK(st.min == 10);
    CHECK(st.max == 100);
    CHECK(st.median == 50);   /* rank ceil(5.0) = 5 */
    CHECK(st.p95 == 100);     /* rank ceil(9.5) = 10 */
    CHECK(st.p99 == 100);     /* rank ceil(9.9) = 10 */
    CHECK(st.mean == 55.0);
    CHECK(memcmp(v, copy, sizeof v) == 0);
}

static void test_empty(void)
{
    stats_t st;
    memset(&st, 0xAB, sizeof st);
    CHECK(stats_compute(NULL, 0, &st) == 0);
    CHECK(st.n == 0);
    CHECK(st.min == 0);
    CHECK(st.max == 0);
    CHECK(st.median == 0);
    CHECK(st.p95 == 0);
    CHECK(st.p99 == 0);
    CHECK(st.mean == 0.0);
}

/* Ranks round up, and the tail percentiles pick out a single slow outlier. */
static void test_nearest_rank_edges(void)
{
    uint64_t v[20];
    for (int i = 0; i < 20; i++) {
        v[i] = (uint64_t)(i + 1) * 10;  /* 10, 20, ..., 200 */
    }
    CHECK(stats_nearest_rank(v, 20, 50) == 100);  /* rank 10 */
    CHECK(stats_nearest_rank(v, 20, 95) == 190);  /* rank 19 */
    CHECK(stats_nearest_rank(v, 20, 99) == 200);  /* rank ceil(19.8) = 20 */
    CHECK(stats_nearest_rank(v, 20, 100) == 200);
    CHECK(stats_nearest_rank(v, 20, 1) == 10);
    CHECK(stats_nearest_rank(v, 20, 0) == 0);     /* out of range */
    CHECK(stats_nearest_rank(v, 20, 101) == 0);
    CHECK(stats_nearest_rank(v, 0, 50) == 0);

    /* 999 fast values and one slow one: only max sees the outlier at
     * n = 1000 for p99 (rank 990), which is what p99 is meant to show. */
    static uint64_t w[1000];
    for (int i = 0; i < 1000; i++) {
        w[i] = 100;
    }
    w[500] = 1000000;
    stats_t st;
    CHECK(stats_compute(w, 1000, &st) == 0);
    CHECK(st.median == 100);
    CHECK(st.p99 == 100);
    CHECK(st.max == 1000000);
}

/* For small n, where pct * n cannot overflow, the overflow-safe rank must
 * agree with the plain formula ceil(pct * n / 100) and stay within 1..n. */
static void test_rank_matches_simple_formula(void)
{
    int mismatches = 0;
    for (size_t n = 1; n <= 1000; n++) {
        for (unsigned pct = 1; pct <= 100; pct++) {
            size_t want = ((size_t)pct * n + 99) / 100;
            size_t got = stats_rank(n, pct);
            if (got != want || got < 1 || got > n) {
                mismatches++;
            }
        }
    }
    CHECK(mismatches == 0);
    CHECK(stats_rank(0, 50) == 0);
    CHECK(stats_rank(10, 0) == 0);
    CHECK(stats_rank(10, 101) == 0);
}

/* n large enough that pct * n would overflow size_t. The expected values
 * are worked out independently from the structure of SIZE_MAX. */
static void test_rank_huge_n(void)
{
    /* SIZE_MAX is 2^32-1 or 2^64-1: odd, and not a multiple of 100. */
    CHECK(SIZE_MAX % 2 == 1);
    CHECK(SIZE_MAX % 100 != 0);

    CHECK(stats_rank(SIZE_MAX, 100) == SIZE_MAX);
    CHECK(stats_rank(SIZE_MAX, 50) == SIZE_MAX / 2 + 1);    /* ceil of an odd n / 2 */
    CHECK(stats_rank(SIZE_MAX, 1) == SIZE_MAX / 100 + 1);   /* ceil(n / 100), n % 100 != 0 */

    /* A multiple of 100: the percentiles are exact. */
    size_t m = (SIZE_MAX / 100) * 100;
    CHECK(stats_rank(m, 99) == 99 * (SIZE_MAX / 100));
    CHECK(stats_rank(m, 95) == 95 * (SIZE_MAX / 100));
    CHECK(stats_rank(m, 50) == 50 * (SIZE_MAX / 100));

    /* The first n where 100 * n overflows (the old formula broke here). */
    size_t first = SIZE_MAX / 100 + 1;
    CHECK(stats_rank(first, 100) == first);

    /* Over huge n, rank never decreases as pct rises and never exceeds n. */
    int bad = 0;
    size_t big[3] = { first, m, SIZE_MAX };
    for (int k = 0; k < 3; k++) {
        size_t prev = 0;
        for (unsigned pct = 1; pct <= 100; pct++) {
            size_t r = stats_rank(big[k], pct);
            if (r < prev || r < 1 || r > big[k]) {
                bad++;
            }
            prev = r;
        }
    }
    CHECK(bad == 0);
}

/* An n whose byte size does not fit in size_t is rejected before any
 * allocation or read, rather than wrapping to a small malloc. */
static void test_compute_size_overflow(void)
{
    uint64_t one[1] = { 7 };  /* must never be read past */
    size_t too_many[2] = { SIZE_MAX / sizeof(uint64_t) + 1, SIZE_MAX };

    for (int k = 0; k < 2; k++) {
        stats_t st;
        memset(&st, 0xAB, sizeof st);
        errno = 0;
        CHECK(stats_compute(one, too_many[k], &st) == -1);
        CHECK(errno == EOVERFLOW);
        CHECK(st.n == 0);
        CHECK(st.min == 0);
        CHECK(st.max == 0);
        CHECK(st.p99 == 0);
        CHECK(st.mean == 0.0);
    }
}

/* Rows are printed in microseconds. */
static void test_print_row(void)
{
    uint64_t v[2] = { 1500, 2500 };  /* ns */
    stats_t st;
    CHECK(stats_compute(v, 2, &st) == 0);

    char buf[256];
    memset(buf, 0, sizeof buf);
    FILE *f = tmpfile();
    CHECK(f != NULL);
    if (f != NULL) {
        stats_print_header(f);
        stats_print_row(f, "append", &st);
        rewind(f);
        char header[256];
        CHECK(fgets(header, sizeof header, f) != NULL);
        CHECK(strstr(header, "p99") != NULL);
        CHECK(fgets(buf, sizeof buf, f) != NULL);
        fclose(f);
    }
    CHECK(strncmp(buf, "append", 6) == 0);
    CHECK(strstr(buf, " 1.5 ") != NULL);  /* min    */
    CHECK(strstr(buf, " 2.0 ") != NULL);  /* mean   */
    CHECK(strstr(buf, " 2.5\n") != NULL); /* max, last column */
}

#define RUN(test)                                                         \
    do {                                                                  \
        int before = failures;                                            \
        test();                                                           \
        if (failures == before) {                                         \
            printf("PASS %s\n", #test);                                   \
        } else {                                                          \
            printf("FAIL %s\n", #test);                                   \
        }                                                                 \
    } while (0)

int main(void)
{
    RUN(test_one_to_hundred);
    RUN(test_single_value);
    RUN(test_unsorted_input_left_alone);
    RUN(test_empty);
    RUN(test_nearest_rank_edges);
    RUN(test_rank_matches_simple_formula);
    RUN(test_rank_huge_n);
    RUN(test_compute_size_overflow);
    RUN(test_print_row);

    printf("\n%d checks, %d failed\n", checks, failures);
    if (failures == 0) {
        return 0;
    }
    return 1;
}
