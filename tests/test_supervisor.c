#include "../src/supervisor/policy.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>

/*
 * Tests for the supervisor's restart policy. CHECK() reports a failure and
 * keeps going, so one run shows every problem. Exit status is 0 only if
 * every check passed. Delays are compared with NEAR() and a tolerance.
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

/* True if `a` is within `tol` of `b`. */
static int near(double a, double b, double tol)
{
    return fabs(a - b) <= tol;
}

#define NEAR(a, b, tol) CHECK(near((a), (b), (tol)))

static void test_exponential_sequence(void)
{
    backoff_t b;
    backoff_init(&b);
    CHECK(b.quick_deaths == 0);

    /* Dying right away, again and again: 1, 2, 4, 8, 16, then the cap. */
    static const double expected[] = { 1, 2, 4, 8, 16, 30, 30, 30, 30 };
    for (unsigned i = 0; i < sizeof expected / sizeof expected[0]; i++) {
        NEAR(backoff_on_death(&b, 0.5), expected[i], 1e-9);
        CHECK(b.quick_deaths == i + 1);
    }
}

static void test_missing_binary(void)
{
    /* A failed exec is a death after 0 s: it gets the same backoff. */
    backoff_t b;
    backoff_init(&b);
    NEAR(backoff_on_death(&b, 0.0), 1.0, 1e-9);
    NEAR(backoff_on_death(&b, 0.0), 2.0, 1e-9);
    NEAR(backoff_on_death(&b, 0.0), 4.0, 1e-9);
    NEAR(backoff_on_death(&b, 0.0), 8.0, 1e-9);
}

static void test_stable_run_resets(void)
{
    backoff_t b;
    backoff_init(&b);
    backoff_on_death(&b, 1.0);
    backoff_on_death(&b, 1.0);
    NEAR(backoff_on_death(&b, 1.0), 4.0, 1e-9);

    /* Staying up 60 s clears it: restart at once, and the next quick death
     * starts the sequence again. */
    NEAR(backoff_on_death(&b, 60.0), 0.0, 1e-9);
    CHECK(b.quick_deaths == 0);
    NEAR(backoff_on_death(&b, 2.0), 1.0, 1e-9);
    NEAR(backoff_on_death(&b, 2.0), 2.0, 1e-9);

    /* A much longer run does too. */
    NEAR(backoff_on_death(&b, 86400.0), 0.0, 1e-9);
    CHECK(b.quick_deaths == 0);
}

static void test_middle_runs(void)
{
    backoff_t b;
    backoff_init(&b);
    backoff_on_death(&b, 1.0);
    backoff_on_death(&b, 1.0);
    CHECK(b.quick_deaths == 2);

    /* Between 10 s and 60 s: restart at once, and the count is unchanged. */
    NEAR(backoff_on_death(&b, 10.0), 0.0, 1e-9);
    CHECK(b.quick_deaths == 2);
    NEAR(backoff_on_death(&b, 30.0), 0.0, 1e-9);
    CHECK(b.quick_deaths == 2);
    NEAR(backoff_on_death(&b, 59.999), 0.0, 1e-9);
    CHECK(b.quick_deaths == 2);

    /* So the next quick death carries on from where it was (the 3rd). */
    NEAR(backoff_on_death(&b, 1.0), 4.0, 1e-9);
    CHECK(b.quick_deaths == 3);

    /* A child that has never died quickly is restarted at once. */
    backoff_t fresh;
    backoff_init(&fresh);
    NEAR(backoff_on_death(&fresh, 25.0), 0.0, 1e-9);
    CHECK(fresh.quick_deaths == 0);
}

static void test_boundaries(void)
{
    backoff_t b;

    /* Under 10 s is quick; 10 s is not. */
    backoff_init(&b);
    NEAR(backoff_on_death(&b, 9.999), 1.0, 1e-9);
    CHECK(b.quick_deaths == 1);
    backoff_init(&b);
    NEAR(backoff_on_death(&b, 10.0), 0.0, 1e-9);
    CHECK(b.quick_deaths == 0);

    /* Just under 60 s does not clear the backoff; 60 s does. */
    backoff_init(&b);
    backoff_on_death(&b, 1.0);
    backoff_on_death(&b, 59.999);
    CHECK(b.quick_deaths == 1);
    backoff_on_death(&b, 60.0);
    CHECK(b.quick_deaths == 0);
}

static void test_cap_and_overflow(void)
{
    backoff_t b;
    backoff_init(&b);
    b.quick_deaths = 100;
    NEAR(backoff_on_death(&b, 1.0), 30.0, 1e-9);
    CHECK(b.quick_deaths == 101);

    /* The count stops at the largest value instead of wrapping to 0. */
    b.quick_deaths = UINT_MAX;
    NEAR(backoff_on_death(&b, 1.0), 30.0, 1e-9);
    CHECK(b.quick_deaths == UINT_MAX);
}

static void test_odd_run_times(void)
{
    backoff_t b;
    backoff_init(&b);

    /* A clock that went backwards, or a NaN, counts as a death after 0 s. */
    NEAR(backoff_on_death(&b, -5.0), 1.0, 1e-9);
    NEAR(backoff_on_death(&b, NAN), 2.0, 1e-9);
    CHECK(b.quick_deaths == 2);
    NEAR(backoff_on_death(&b, -INFINITY), 4.0, 1e-9);
}

static void test_independent(void)
{
    backoff_t hub;
    backoff_t reader;
    backoff_init(&hub);
    backoff_init(&reader);

    backoff_on_death(&hub, 1.0);
    backoff_on_death(&hub, 1.0);
    NEAR(backoff_on_death(&reader, 1.0), 1.0, 1e-9);  /* its own count */
    NEAR(backoff_on_death(&hub, 1.0), 4.0, 1e-9);
}

static void run(const char *name, void (*test)(void))
{
    int before = failures;
    test();
    if (failures == before) {
        printf("PASS %s\n", name);
    } else {
        printf("FAIL %s\n", name);
    }
}

#define RUN(test) run(#test, test)

int main(void)
{
    RUN(test_exponential_sequence);
    RUN(test_missing_binary);
    RUN(test_stable_run_resets);
    RUN(test_middle_runs);
    RUN(test_boundaries);
    RUN(test_cap_and_overflow);
    RUN(test_odd_run_times);
    RUN(test_independent);

    printf("\n%d checks, %d failed\n", checks, failures);
    if (failures == 0) {
        return 0;
    }
    return 1;
}
