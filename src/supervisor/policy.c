#include "policy.h"

#include <limits.h>

/* The largest count whose doubled wait is still below the cap (2^5 = 32 is
 * already above 30, so the 6th quick death and later all wait the cap). */
#define MAX_DOUBLINGS 5

void backoff_init(backoff_t *b)
{
    b->quick_deaths = 0;
}

double backoff_on_death(backoff_t *b, double ran_s)
{
    if (!(ran_s >= 0.0)) {
        ran_s = 0.0;  /* negative or NaN */
    }

    if (ran_s >= POLICY_STABLE_S) {
        b->quick_deaths = 0;
    }

    if (ran_s >= POLICY_QUICK_DEATH_S) {
        return 0.0;
    }

    if (b->quick_deaths < UINT_MAX) {
        b->quick_deaths++;
    }
    double wait_s = POLICY_BACKOFF_CAP_S;
    if (b->quick_deaths <= MAX_DOUBLINGS + 1) {
        wait_s = (double)(1u << (b->quick_deaths - 1));
        if (wait_s > POLICY_BACKOFF_CAP_S) {
            wait_s = POLICY_BACKOFF_CAP_S;
        }
    }
    return wait_s;
}
