/* Needed for sigaction, pselect, clock_gettime, and the socket calls under -std=c17. */
#define _XOPEN_SOURCE 700

#include "hub_state.h"
#include "../analysis/mold.h"
#include "../common/ipc.h"
#include "../common/logtime.h"
#include "../common/sample.h"
#include "../store/applog.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/*
 * The hub (Mechanism E). The sensor processes connect to its Unix socket and
 * send one sample_t per message. For each sample the hub appends it to the
 * log, tracks the sensors (sequence gaps, reader restarts, staleness), and
 * when a humidity + air temperature pair is complete it runs the mold
 * analysis and prints one status line. The decisions themselves are in
 * hub_state.c; this file does the I/O.
 *
 * stdout gets the status lines. stderr gets timestamped event logs.
 *
 * Exit status: 0 on a clean stop (SIGINT or SIGTERM); 1 on a fatal error
 * (the log cannot be opened, the socket cannot be set up or another hub is
 * using it, a system call fails, or the log cannot be closed); 2 on bad
 * command-line arguments.
 */

#ifndef HUB_COMMIT
#define HUB_COMMIT "unknown"  /* the Makefile passes the real one */
#endif

#define DEFAULT_SOCK         "./hub.sock"
#define DEFAULT_LOG          "./hub.log"
#define DEFAULT_SYNC_S       300.0
#define DEFAULT_HEARTBEAT_S  3600.0
#define DEFAULT_STALE_S      90.0
#define MAX_SECONDS          86400.0
#define MAX_CLIENTS          8
#define LISTEN_BACKLOG       8
#define STALE_TICK_NS        1000000000LL
#define NS_PER_S             1000000000LL

#define DEFAULT_RETAIN_DAYS  30.0
#define MAX_RETAIN_DAYS      36500.0
/* The wall clock before this (2025-01-01) cannot be right: the Pi has no RTC
 * and starts with the wrong time until it is set, and pruning against a
 * wrong clock would delete good data. */
#define CLOCK_SET_AFTER_MS   1735689600000LL
#ifndef HUB_PRUNE_INTERVAL_S
#define HUB_PRUNE_INTERVAL_S 86400  /* only a build for testing changes this */
#endif
#define PRUNE_RETRY_S        3600   /* when the clock looked unset */

typedef struct {
    const char *sock_path;
    const char *log_path;
    double      sync_s;
    double      heartbeat_s;
    double      stale_s;
    double      retain_days;
} options_t;

typedef struct {
    int      fd;       /* -1 when the slot is free */
    unsigned id;
    ipc_rx_t rx;
    unsigned sensors;  /* bit per hub sensor slot seen from this client */
    bool     drop;     /* set when the client sent something that is not a sample */
} client_t;

typedef struct {
    options_t     opts;
    applog_t     *log;
    int           listen_fd;
    bool          bound;  /* we created the socket file, so we remove it */

    mold_state_t  mold;
    mold_result_t result;
    bool          have_result;

    hub_state_t   state;
    client_t      clients[MAX_CLIENTS];
    unsigned      next_client_id;
    int64_t       start_ns;

    unsigned long long received;
    unsigned long long appended;
    unsigned long long append_failures;
    unsigned long long rejected;  /* samples that failed validation */
    unsigned long long syncs;
    unsigned long long sync_failures;
    unsigned long long pruned;  /* records removed by retention, in total */
    int64_t       next_prune_ns;

    bool          append_failing;
    bool          sync_failing;
    bool          accept_failing;
} hub_t;

/* Set by the signal handler; checked by the main loop. */
static volatile sig_atomic_t stop_requested;

static void on_signal(int signo)
{
    (void)signo;
    stop_requested = 1;
}

/* Timestamped line on stderr. */
static void hub_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void hub_log(const char *fmt, ...)
{
    char ts[LOG_TIMESTAMP_SIZE];
    if (log_timestamp(time(NULL), ts, sizeof ts) != 0) {
        snprintf(ts, sizeof ts, "unknown-time");
    }
    char msg[1536];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    fprintf(stderr, "hub: %s: %s\n", ts, msg);
}

/* Log `what` and the current errno, then exit with status 1. */
static void die(const char *what)
{
    int saved = errno;
    hub_log("fatal: %s: %s", what, strerror(saved));
    exit(1);
}

static void usage(FILE *to)
{
    fprintf(to,
            "usage: hub [--sock PATH] [--log PATH] [--sync-every SECONDS]\n"
            "           [--heartbeat SECONDS] [--stale SECONDS] [--retain-days DAYS]\n"
            "  --sock PATH           Unix socket the readers connect to (default %s)\n"
            "  --log PATH            log file (default %s)\n"
            "  --sync-every SECONDS  time between fsyncs, > 0 (default %.0f)\n"
            "  --heartbeat SECONDS   time between heartbeat lines, > 0 (default %.0f)\n"
            "  --stale SECONDS       a sensor with no OK sample for this long is stale,\n"
            "                        > 0 (default %.0f)\n"
            "  --retain-days DAYS    keep readings this many days; older ones are removed\n"
            "                        at startup and every 24 hours, > 0 (default %.0f)\n",
            DEFAULT_SOCK, DEFAULT_LOG, DEFAULT_SYNC_S, DEFAULT_HEARTBEAT_S,
            DEFAULT_STALE_S, DEFAULT_RETAIN_DAYS);
}

/* Parse a number of seconds above 0 and at most MAX_SECONDS. */
static bool parse_seconds(const char *arg, double *out)
{
    char *end = NULL;
    errno = 0;
    double v = strtod(arg, &end);
    if (errno != 0 || end == arg || *end != '\0' || !(v > 0.0) || v > MAX_SECONDS) {
        return false;
    }
    *out = v;
    return true;
}

/* Parse a number of days above 0 and at most MAX_RETAIN_DAYS. */
static bool parse_days(const char *arg, double *out)
{
    char *end = NULL;
    errno = 0;
    double v = strtod(arg, &end);
    if (errno != 0 || end == arg || *end != '\0' || !(v > 0.0) || v > MAX_RETAIN_DAYS) {
        return false;
    }
    *out = v;
    return true;
}

/* Returns 0 to run, 1 if --help was shown, -1 on a bad argument. */
static int parse_args(int argc, char **argv, options_t *opts)
{
    opts->sock_path = DEFAULT_SOCK;
    opts->log_path = DEFAULT_LOG;
    opts->sync_s = DEFAULT_SYNC_S;
    opts->heartbeat_s = DEFAULT_HEARTBEAT_S;
    opts->stale_s = DEFAULT_STALE_S;
    opts->retain_days = DEFAULT_RETAIN_DAYS;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "--help") == 0) {
            usage(stdout);
            return 1;
        }

        bool is_sock = strcmp(arg, "--sock") == 0;
        bool is_log = strcmp(arg, "--log") == 0;
        bool is_sync = strcmp(arg, "--sync-every") == 0;
        bool is_heartbeat = strcmp(arg, "--heartbeat") == 0;
        bool is_stale = strcmp(arg, "--stale") == 0;
        bool is_retain = strcmp(arg, "--retain-days") == 0;
        if (!is_sock && !is_log && !is_sync && !is_heartbeat && !is_stale && !is_retain) {
            fprintf(stderr, "hub: unknown argument: %s\n", arg);
            return -1;
        }
        if (i + 1 >= argc) {
            fprintf(stderr, "hub: %s needs a value\n", arg);
            return -1;
        }
        i++;
        const char *value = argv[i];

        if (is_sock) {
            if (!ipc_path_fits(value)) {
                fprintf(stderr, "hub: --sock path is empty or too long: %s\n", value);
                return -1;
            }
            opts->sock_path = value;
        } else if (is_log) {
            if (value[0] == '\0') {
                fprintf(stderr, "hub: --log path is empty\n");
                return -1;
            }
            opts->log_path = value;
        } else if (is_retain) {
            if (!parse_days(value, &opts->retain_days)) {
                fprintf(stderr,
                        "hub: --retain-days must be a number above 0 and at most %.0f: %s\n",
                        MAX_RETAIN_DAYS, value);
                return -1;
            }
        } else {
            double *target = &opts->stale_s;
            if (is_sync) {
                target = &opts->sync_s;
            } else if (is_heartbeat) {
                target = &opts->heartbeat_s;
            }
            if (!parse_seconds(value, target)) {
                fprintf(stderr,
                        "hub: %s must be a number above 0 and at most %.0f: %s\n",
                        arg, MAX_SECONDS, value);
                return -1;
            }
        }
    }
    return 0;
}

/* Monotonic clock in nanoseconds, used for scheduling and ages. */
static int64_t mono_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        die("clock_gettime(CLOCK_MONOTONIC)");
    }
    return (int64_t)ts.tv_sec * NS_PER_S + ts.tv_nsec;
}

/* Wall-clock time in milliseconds since the Unix epoch (what sample timestamps use). */
static int64_t realtime_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        die("clock_gettime(CLOCK_REALTIME)");
    }
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static const char *level_name(mold_level_t level)
{
    switch (level) {
    case MOLD_OK:
        return "OK";
    case MOLD_WATCH:
        return "WATCH";
    case MOLD_RISK:
        return "RISK";
    default:
        return "UNKNOWN";
    }
}

static int64_t seconds_to_ns(double s)
{
    int64_t ns = (int64_t)(s * (double)NS_PER_S);
    if (ns < 1) {
        ns = 1;
    }
    return ns;
}

/* ---- clients ---- */

/* "client 3 (si7021_rh+si7021_temp)", or "client 3 (sensor unknown)". */
static void describe_client(const client_t *c, char *buf, size_t size)
{
    char names[96];
    names[0] = '\0';
    for (int i = 0; i < HUB_SENSORS; i++) {
        if ((c->sensors & (1u << i)) != 0) {
            if (names[0] != '\0') {
                strncat(names, "+", sizeof names - strlen(names) - 1);
            }
            strncat(names, hub_sensor_name(i), sizeof names - strlen(names) - 1);
        }
    }
    if (names[0] == '\0') {
        snprintf(buf, size, "client %u (sensor unknown)", c->id);
    } else {
        snprintf(buf, size, "client %u (%s)", c->id, names);
    }
}

static int connected_clients(const hub_t *h)
{
    int n = 0;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (h->clients[i].fd >= 0) {
            n++;
        }
    }
    return n;
}

static void drop_client(hub_t *h, client_t *c, const char *why)
{
    char who[160];
    describe_client(c, who, sizeof who);
    size_t pending = ipc_rx_pending(&c->rx);
    if (pending > 0) {
        hub_log("%s disconnected: %s (dropped %zu bytes of an incomplete sample)",
                who, why, pending);
    } else {
        hub_log("%s disconnected: %s", who, why);
    }
    close(c->fd);  /* nothing useful to do if closing a socket fails */
    c->fd = -1;
    (void)h;
}

static void accept_client(hub_t *h)
{
    int fd = accept(h->listen_fd, NULL, NULL);
    if (fd < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ||
            errno == ECONNABORTED) {
            return;
        }
        if (!h->accept_failing) {
            hub_log("accept failed: %s", strerror(errno));
        }
        h->accept_failing = true;
        return;
    }
    h->accept_failing = false;

    client_t *slot = NULL;
    for (int i = 0; i < MAX_CLIENTS && slot == NULL; i++) {
        if (h->clients[i].fd < 0) {
            slot = &h->clients[i];
        }
    }
    if (slot == NULL) {
        hub_log("rejected a connection: already at %d clients", MAX_CLIENTS);
        close(fd);
        return;
    }

    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0 ||
        fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
        hub_log("rejected a connection: cannot set it up: %s", strerror(errno));
        close(fd);
        return;
    }

    memset(slot, 0, sizeof *slot);
    slot->fd = fd;
    h->next_client_id++;
    slot->id = h->next_client_id;
    ipc_rx_init(&slot->rx);
    hub_log("client %u connected (sensor unknown) [%d connected]", slot->id,
            connected_clients(h));
}

/* ---- samples ---- */

static void print_status(const char *ts, const mold_input_t *in,
                         const mold_result_t *r)
{
    printf("%s air=%.1fC rh=%.1f%% ", ts, in->air_temp_c, in->air_rh_pct);
    if (in->have_surface) {
        printf("surface=%.1fC ", in->surface_temp_c);
    } else {
        printf("surface=- ");
    }
    printf("dew=%.1fC surface_rh=%.1f%% condensation=%d favorable=%d "
           "degraded=%d wet_hours=%.3f level=%s\n",
           r->dew_point_c, r->surface_rh_pct, (int)r->condensation,
           (int)r->favorable, (int)r->degraded, r->wet_hours,
           level_name(r->level));
}

/* A humidity + air temperature pair is complete: run the mold analysis. */
static void run_analysis(hub_t *h, const hub_event_t *ev, int64_t now_ns)
{
    mold_input_t in;
    memset(&in, 0, sizeof in);
    in.have_air = ev->pair_air_ok;
    if (in.have_air) {
        in.air_temp_c = ev->pair_air_temp_c;
        in.air_rh_pct = ev->pair_rh_pct;
    }
    double surface = 0.0;
    in.have_surface = hub_state_surface(&h->state, now_ns, &surface);
    if (in.have_surface) {
        in.surface_temp_c = surface;
    }

    char ts[LOG_TIMESTAMP_SIZE];
    if (log_timestamp(time(NULL), ts, sizeof ts) != 0) {
        snprintf(ts, sizeof ts, "unknown-time");
    }

    mold_result_t result;
    double dt_s = hub_state_dt(&h->state, now_ns);
    if (mold_update(&h->mold, &in, dt_s, &result) != 0) {
        printf("%s no air data\n", ts);
    } else {
        hub_state_mark_update(&h->state, now_ns);
        h->result = result;
        h->have_result = true;
        print_status(ts, &in, &result);
    }
    if (fflush(stdout) != 0) {
        die("writing to stdout");
    }
}

static void append_sample(hub_t *h, const sample_t *s)
{
    if (applog_append(h->log, s) != 0) {
        h->append_failures++;
        if (!h->append_failing) {
            hub_log("log append failed: %s", strerror(errno));
        }
        h->append_failing = true;
    } else {
        h->appended++;
        if (h->append_failing) {
            hub_log("log append recovered");
        }
        h->append_failing = false;
    }
}

static void handle_sample(hub_t *h, client_t *c, const sample_t *s, int64_t now_ns)
{
    h->received++;
    append_sample(h, s);

    hub_event_t ev;
    if (hub_state_on_sample(&h->state, s, now_ns, &ev) != 0) {
        return;  /* the caller validated it, so this cannot happen */
    }
    c->sensors |= 1u << ev.sensor;

    const char *stream = hub_stream_name(hub_stream_of(ev.sensor));
    switch (ev.seq.kind) {
    case HUB_SEQ_GAP:
        hub_log("%s: %u samples lost (seq %u -> %u)", stream,
                (unsigned)ev.seq.lost, (unsigned)ev.seq.prev, (unsigned)ev.seq.seq);
        break;
    case HUB_SEQ_RESET:
        hub_log("%s: reader restarted (seq %u -> 0)", stream, (unsigned)ev.seq.prev);
        break;
    case HUB_SEQ_BACKWARDS:
        hub_log("%s: seq went backwards (%u -> %u)", stream,
                (unsigned)ev.seq.prev, (unsigned)ev.seq.seq);
        break;
    case HUB_SEQ_FIRST:
    case HUB_SEQ_OK:
        break;
    }

    if (ev.recovered) {
        hub_log("sensor %s recovered", hub_sensor_name(ev.sensor));
    }
    if (ev.pair_ready) {
        run_analysis(h, &ev, now_ns);
    }
}

typedef struct {
    hub_t   *hub;
    client_t *client;
    int64_t  now_ns;
} feed_ctx_t;

/* ipc_rx_feed() callback: one complete message from a client. */
static int on_message(const sample_t *s, void *ctx)
{
    feed_ctx_t *f = ctx;
    if (!hub_sample_valid(s)) {
        f->hub->rejected++;
        f->client->drop = true;
        return 1;  /* the stream cannot be trusted any more */
    }
    handle_sample(f->hub, f->client, s, f->now_ns);
    return 0;
}

static void service_client(hub_t *h, client_t *c, int64_t now_ns)
{
    uint8_t buf[512];
    ssize_t n = read(c->fd, buf, sizeof buf);
    if (n < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            drop_client(h, c, strerror(errno));
        }
        return;
    }
    if (n == 0) {
        drop_client(h, c, "closed by the reader");
        return;
    }

    feed_ctx_t f;
    f.hub = h;
    f.client = c;
    f.now_ns = now_ns;
    ipc_rx_feed(&c->rx, buf, (size_t)n, on_message, &f);
    if (c->drop) {
        drop_client(h, c, "sent an invalid sample");
    }
}

/* ---- timers ---- */

static void check_stale(hub_t *h, int64_t now_ns)
{
    int newly[HUB_SENSORS];
    int n = hub_state_tick(&h->state, now_ns, newly);
    for (int i = 0; i < n; i++) {
        hub_log("sensor %s stale, degraded", hub_sensor_name(newly[i]));
    }
}

static void sync_log(hub_t *h)
{
    if (applog_sync(h->log) != 0) {
        h->sync_failures++;
        if (!h->sync_failing) {
            hub_log("log sync failed: %s", strerror(errno));
        }
        h->sync_failing = true;
    } else {
        h->syncs++;
        if (h->sync_failing) {
            hub_log("log sync recovered");
        }
        h->sync_failing = false;
    }
}

/*
 * Remove readings older than --retain-days (applog_prune). A failure is
 * logged and is not fatal: the log stays valid, and it is tried again at the
 * next time. Nothing else touches the log while this runs, because the hub
 * is single-threaded.
 */
static void prune_log(hub_t *h)
{
    int64_t now_ns = mono_ns();
    int64_t now_ms = realtime_ms();
    if (now_ms < CLOCK_SET_AFTER_MS) {
        hub_log("retention: skipped, the clock looks unset (before 2025-01-01); "
                "trying again in %ds", PRUNE_RETRY_S);
        h->next_prune_ns = now_ns + (int64_t)PRUNE_RETRY_S * NS_PER_S;
        return;
    }
    h->next_prune_ns = now_ns + (int64_t)HUB_PRUNE_INTERVAL_S * NS_PER_S;

    int64_t cutoff_ms = now_ms - (int64_t)(h->opts.retain_days * (double)APPLOG_DAY_MS);
    applog_prune_t result;
    memset(&result, 0, sizeof result);
    if (applog_prune(h->log, cutoff_ms, &result) == 0) {
        h->pruned += result.records_removed;
        if (result.records_removed > 0) {
            hub_log("retention: removed %zu records older than %g days, kept %zu",
                    result.records_removed, h->opts.retain_days, result.records_kept);
        } else {
            hub_log("retention: nothing older than %g days, kept %zu records",
                    h->opts.retain_days, result.records_kept);
        }
    } else {
        int err = errno;
        h->pruned += result.records_removed;
        if (result.records_removed > 0) {
            hub_log("retention: removed %zu records older than %g days, but syncing "
                    "the directory failed: %s", result.records_removed,
                    h->opts.retain_days, strerror(err));
        } else {
            hub_log("retention: failed, the log is unchanged: %s", strerror(err));
        }
    }
}

/*
 * The process's memory use in kilobytes. On Linux this is the current RSS
 * (VmRSS from /proc/self/status), labeled "rss_kb", so a soak run can plot
 * it over time. Elsewhere, or if that file cannot be read, it is the peak
 * RSS from getrusage, labeled "rss_peak_kb".
 */
static long memory_kb(const char **label)
{
#ifdef __linux__
    FILE *f = fopen("/proc/self/status", "r");
    if (f != NULL) {
        char text[8192];
        size_t n = fread(text, 1, sizeof text - 1, f);
        text[n] = '\0';
        fclose(f);
        long kb = hub_parse_vmrss_kb(text);
        if (kb >= 0) {
            *label = "rss_kb";
            return kb;
        }
    }
#endif
    *label = "rss_peak_kb";
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) != 0) {
        return -1;
    }
#ifdef __APPLE__
    return (long)(ru.ru_maxrss / 1024);  /* bytes on macOS */
#else
    return (long)ru.ru_maxrss;           /* kilobytes elsewhere */
#endif
}

/* "12s" for an age, or "-" if there is none. */
static void format_age(char *buf, size_t size, bool have, int64_t ref_ns, int64_t now_ns)
{
    if (!have) {
        snprintf(buf, size, "-");
    } else {
        snprintf(buf, size, "%llds", (long long)((now_ns - ref_ns) / NS_PER_S));
    }
}

static void heartbeat(const hub_t *h, int64_t now_ns, const char *what)
{
    const char *mem_label;
    long mem_kb = memory_kb(&mem_label);

    double cpu_s = 0.0;
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        cpu_s = (double)ru.ru_utime.tv_sec + (double)ru.ru_utime.tv_usec / 1e6 +
                (double)ru.ru_stime.tv_sec + (double)ru.ru_stime.tv_usec / 1e6;
    }

    char sensors[640];
    sensors[0] = '\0';
    for (int i = 0; i < HUB_SENSORS; i++) {
        const hub_sensor_t *s = &h->state.sensor[i];
        char seen[24];
        char ok_age[24];
        format_age(seen, sizeof seen, s->have_seen, s->last_seen_ns, now_ns);
        format_age(ok_age, sizeof ok_age, s->have_ok, s->last_ok_ns, now_ns);
        char part[192];
        snprintf(part, sizeof part, " %s[ok=%llu err=%llu seen=%s ok_age=%s stale=%d]",
                 hub_sensor_name(i), (unsigned long long)s->ok,
                 (unsigned long long)s->err, seen, ok_age, (int)s->stale);
        strncat(sensors, part, sizeof sensors - strlen(sensors) - 1);
    }

    const char *level = "-";
    const char *degraded = "-";
    char wet[24];
    snprintf(wet, sizeof wet, "-");
    if (h->have_result) {
        level = level_name(h->mold.level);
        snprintf(wet, sizeof wet, "%.3f", h->mold.wet_hours);
        if (h->result.degraded) {
            degraded = "1";
        } else {
            degraded = "0";
        }
    }

    hub_log("%s: uptime=%llds pid=%d %s=%ld cpu=%.2fs clients=%d received=%llu "
            "appended=%llu append_failures=%llu rejected=%llu gaps=%llu lost=%llu "
            "resets=%llu unpaired=%llu syncs=%llu sync_failures=%llu pruned=%llu level=%s "
            "wet_hours=%s degraded=%s |%s",
            what, (long long)((now_ns - h->start_ns) / NS_PER_S), (int)getpid(),
            mem_label, mem_kb, cpu_s, connected_clients(h), h->received,
            h->appended, h->append_failures, h->rejected,
            (unsigned long long)h->state.gaps, (unsigned long long)h->state.lost,
            (unsigned long long)h->state.resets,
            (unsigned long long)h->state.unpaired, h->syncs, h->sync_failures,
            h->pruned, level, wet, degraded, sensors);
}

/* ---- startup ---- */

/*
 * Set up the listening socket at `path`. A leftover socket file is removed,
 * but only if it is a socket and no hub answers on it; anything else is
 * left alone and is an error. Returns the listening fd, or -1 (logged).
 */
static int open_listener(const char *path)
{
    struct stat st;
    if (lstat(path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            hub_log("fatal: %s exists and is not a socket; not touching it", path);
            return -1;
        }
        int probe = ipc_connect(path);
        if (probe >= 0) {
            close(probe);
            hub_log("fatal: another hub is already listening on %s", path);
            return -1;
        }
        if (errno != ECONNREFUSED && errno != ENOENT) {
            hub_log("fatal: cannot tell whether %s is in use: %s", path,
                    strerror(errno));
            return -1;
        }
        if (unlink(path) != 0 && errno != ENOENT) {
            hub_log("fatal: cannot remove the stale socket %s: %s", path,
                    strerror(errno));
            return -1;
        }
        hub_log("removed stale socket %s", path);
    } else if (errno != ENOENT) {
        hub_log("fatal: cannot check %s: %s", path, strerror(errno));
        return -1;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        hub_log("fatal: socket: %s", strerror(errno));
        return -1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, strlen(path));  /* ipc_path_fits() checked the length */
    if (bind(fd, (const struct sockaddr *)&addr, sizeof addr) != 0) {
        hub_log("fatal: bind %s: %s", path, strerror(errno));
        close(fd);
        return -1;
    }

    /* From here the socket file exists, so every failure removes it. */
    int flags = fcntl(fd, F_GETFL);
    if (chmod(path, 0600) != 0 || listen(fd, LISTEN_BACKLOG) != 0 ||
        fcntl(fd, F_SETFD, FD_CLOEXEC) != 0 || flags < 0 ||
        fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        hub_log("fatal: setting up %s: %s", path, strerror(errno));
        close(fd);
        unlink(path);
        return -1;
    }
    return fd;
}

static void install_signals(sigset_t *unblocked)
{
    /* Stop on SIGINT/SIGTERM; ignore SIGPIPE so a closed stdout shows up
     * as a write error instead of killing the process silently. */
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGINT, &sa, NULL) != 0) {
        die("sigaction(SIGINT)");
    }
    if (sigaction(SIGTERM, &sa, NULL) != 0) {
        die("sigaction(SIGTERM)");
    }
    struct sigaction ignore;
    memset(&ignore, 0, sizeof ignore);
    ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    if (sigaction(SIGPIPE, &ignore, NULL) != 0) {
        die("sigaction(SIGPIPE)");
    }

    /* Keep the stop signals blocked except inside pselect(), so a signal
     * cannot slip in between checking the flag and going to sleep. */
    sigset_t block;
    sigemptyset(&block);
    sigaddset(&block, SIGINT);
    sigaddset(&block, SIGTERM);
    if (sigprocmask(SIG_BLOCK, &block, unblocked) != 0) {
        die("sigprocmask");
    }
}

static int run_hub(const options_t *opts)
{
    hub_t *h = calloc(1, sizeof *h);
    if (h == NULL) {
        die("calloc");
    }
    h->opts = *opts;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        h->clients[i].fd = -1;
    }
    h->listen_fd = -1;
    mold_init(&h->mold);
    h->start_ns = mono_ns();
    hub_state_init(&h->state, opts->stale_s, h->start_ns);

    hub_log("starting: pid=%d commit=%s sock=%s log=%s sync_every=%.0fs "
            "heartbeat=%.0fs stale=%.0fs retain_days=%g max_clients=%d",
            (int)getpid(), HUB_COMMIT, opts->sock_path, opts->log_path,
            opts->sync_s, opts->heartbeat_s, opts->stale_s, opts->retain_days,
            MAX_CLIENTS);

    applog_recovery_t rec;
    h->log = applog_open(opts->log_path, &rec);
    if (h->log == NULL) {
        hub_log("fatal: cannot open log %s: %s", opts->log_path, strerror(errno));
        return 1;
    }
    hub_log("recovery: records_kept=%zu bytes_truncated=%zu", rec.records_ok,
            rec.bytes_truncated);

    /* Retention runs before the hub listens, so no sample is being appended. */
    prune_log(h);

    /* Listen only now that the log is ready for the samples. */
    h->listen_fd = open_listener(opts->sock_path);
    if (h->listen_fd < 0) {
        applog_close(h->log);
        return 1;
    }
    h->bound = true;
    hub_log("listening on %s", opts->sock_path);

    sigset_t unblocked;
    install_signals(&unblocked);

    int64_t sync_ns = seconds_to_ns(opts->sync_s);
    int64_t heartbeat_ns = seconds_to_ns(opts->heartbeat_s);
    int64_t next_tick = h->start_ns + STALE_TICK_NS;
    int64_t next_sync = h->start_ns + sync_ns;
    int64_t next_heartbeat = h->start_ns + heartbeat_ns;

    while (!stop_requested) {
        int64_t now = mono_ns();
        int64_t next = next_tick;
        if (next_sync < next) {
            next = next_sync;
        }
        if (next_heartbeat < next) {
            next = next_heartbeat;
        }
        if (h->next_prune_ns < next) {
            next = h->next_prune_ns;
        }
        int64_t wait_ns = next - now;
        if (wait_ns < 0) {
            wait_ns = 0;
        }
        struct timespec timeout;
        timeout.tv_sec = (time_t)(wait_ns / NS_PER_S);
        timeout.tv_nsec = (long)(wait_ns % NS_PER_S);

        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(h->listen_fd, &readable);
        int max_fd = h->listen_fd;
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (h->clients[i].fd >= 0) {
                FD_SET(h->clients[i].fd, &readable);
                if (h->clients[i].fd > max_fd) {
                    max_fd = h->clients[i].fd;
                }
            }
        }

        int ready = pselect(max_fd + 1, &readable, NULL, NULL, &timeout, &unblocked);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;  /* a stop signal ends the loop at the top */
            }
            die("pselect");
        }

        now = mono_ns();
        if (ready > 0) {
            if (FD_ISSET(h->listen_fd, &readable)) {
                accept_client(h);
            }
            for (int i = 0; i < MAX_CLIENTS; i++) {
                if (h->clients[i].fd >= 0 && FD_ISSET(h->clients[i].fd, &readable)) {
                    service_client(h, &h->clients[i], now);
                }
            }
        }

        if (now >= next_tick) {
            check_stale(h, now);
            next_tick = now + STALE_TICK_NS;
        }
        if (now >= next_sync) {
            sync_log(h);
            next_sync = now + sync_ns;
        }
        if (now >= h->next_prune_ns) {
            prune_log(h);
        }
        if (now >= next_heartbeat) {
            heartbeat(h, now, "heartbeat");
            next_heartbeat = now + heartbeat_ns;
        }
    }

    /* Shutdown: final heartbeat, close the log, remove the socket. */
    hub_log("stopping");
    heartbeat(h, mono_ns(), "final heartbeat");
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (h->clients[i].fd >= 0) {
            close(h->clients[i].fd);
            h->clients[i].fd = -1;
        }
    }
    close(h->listen_fd);

    int status = 0;
    if (applog_close(h->log) != 0) {
        hub_log("closing the log failed: %s", strerror(errno));
        status = 1;
    }
    if (h->bound && unlink(opts->sock_path) != 0) {
        hub_log("cannot remove the socket %s: %s", opts->sock_path, strerror(errno));
        status = 1;
    }
    if (status == 0) {
        hub_log("shutdown: clean");
    } else {
        hub_log("shutdown: with errors");
    }
    free(h);
    return status;
}

int main(int argc, char **argv)
{
    options_t opts;
    int parsed = parse_args(argc, argv, &opts);
    if (parsed > 0) {
        return 0;
    }
    if (parsed < 0) {
        usage(stderr);
        return 2;
    }
    return run_hub(&opts);
}
