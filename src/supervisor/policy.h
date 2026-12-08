#ifndef POLICY_H
#define POLICY_H

/*
 * The supervisor's restart decision (Mechanism E): how long to wait before
 * restarting a child that died. Pure logic: no I/O and no clocks; the caller
 * measures how long the child ran.
 *
 * A child that dies quickly is probably failing for a reason that a restart
 * will not fix (a missing binary, a bad option, a socket that is in use), so
 * restarting it at once would only spin. Each quick death in a row doubles
 * the wait, up to a cap. A child that stays up for a while is trusted again.
 */

/* All starting values to tune. */
#define POLICY_QUICK_DEATH_S  10.0  /* dying sooner than this after starting is "quick" */
#define POLICY_STABLE_S       60.0  /* running at least this long clears the backoff */
#define POLICY_BACKOFF_CAP_S  30.0  /* the longest wait */

/* One per child. */
typedef struct {
    unsigned quick_deaths;  /* quick deaths in a row, as of the last death */
} backoff_t;

void backoff_init(backoff_t *b);

/*
 * The child ran for `ran_s` seconds and died. Returns how many seconds to
 * wait before restarting it, and updates `b`:
 *   - ran_s >= POLICY_STABLE_S: the backoff is cleared first.
 *   - ran_s < POLICY_QUICK_DEATH_S: a quick death. The wait is 1, 2, 4, 8, ...
 *     seconds for the 1st, 2nd, 3rd, 4th ... quick death in a row, never more
 *     than POLICY_BACKOFF_CAP_S.
 *   - otherwise (between the two): restart at once, and leave the count as
 *     it was, so a child that keeps dying every 30 s does not clear an
 *     earlier backoff.
 * A failed exec or fork is a death after 0 s, so it is a quick death. A
 * negative or NaN `ran_s` counts as 0.
 */
double backoff_on_death(backoff_t *b, double ran_s);

#endif /* POLICY_H */
