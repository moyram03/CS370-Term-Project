/* Needed for sigaction, pselect, waitpid, setpgid, and clock_gettime under -std=c17. */
#define _XOPEN_SOURCE 700

#include "policy.h"
#include "../common/ipc.h"
#include "../common/logtime.h"
#include "../hub/hub_state.h"

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef __linux__
#include <sys/prctl.h>
#endif

/*
 * The supervisor (Mechanism E). It starts the hub, then the two sensor
 * readers, and keeps them running: when a child dies it logs how, and
 * restarts it (immediately, or after a backoff if it keeps dying quickly;
 * see policy.h). A hub restart does not need the readers restarted, because
 * they reconnect on their own.
 *
 * Children inherit stdout and stderr, so redirecting the supervisor
 * redirects everything. Each child runs in its own process group, so a
 * Ctrl-C in the terminal reaches only the supervisor, which then stops the
 * children in order.
 *
 * Orphans: on Linux each child asks the kernel (PR_SET_PDEATHSIG) to send it
 * SIGTERM if the supervisor dies, even by SIGKILL, so a killed supervisor
 * does not leave readers or a hub running that would block the next hub. That
 * is Linux only. On macOS there is no such mechanism, so after a
 * `kill -9` of the supervisor the children keep running.
 *
 * Exit status: 0 on a clean stop (SIGINT or SIGTERM); 1 on a fatal error, or
 * if a child could not be stopped; 2 on bad command-line arguments.
 */

#define DEFAULT_BINDIR      "./build"
#define DEFAULT_SOCK        "./hub.sock"
#define DEFAULT_HEARTBEAT_S 3600.0
#define MAX_SECONDS         86400.0
#define PATH_LEN            512
#define MAX_ARGS            16
#define NUM_CHILDREN        3
#define HUB_WAIT_S          10     /* how long to wait for the hub to accept connections */
#define PROBE_POLL_NS       100000000LL
#define STOP_WAIT_S         5      /* after SIGTERM, before SIGKILL */
#define KILL_WAIT_S         2      /* after SIGKILL, before giving up */
#define NS_PER_S            1000000000LL

enum { CHILD_HUB = 0, CHILD_DS18B20 = 1, CHILD_SI7021 = 2 };

typedef struct {
    const char *bindir;
    const char *sock_path;
    const char *log_path;      /* NULL if not given: not passed on */
    const char *interval;      /* the option strings are passed on as given */
    const char *stale;
    const char *heartbeat;
    const char *w1_dir;
    const char *bus;
    double      heartbeat_s;   /* our own heartbeat */
} options_t;

typedef struct {
    const char *name;
    char        path[PATH_LEN];
    char       *argv[MAX_ARGS];
    pid_t       pid;              /* > 0 while running */
    bool        started_once;
    bool        restart_pending;  /* waiting out a backoff */
    bool        stopped;          /* stopped during shutdown */
    int64_t     start_ns;         /* when the running process was started */
    int64_t     restart_at_ns;
    unsigned    restarts;         /* starts after the first */
    backoff_t   backoff;
} child_t;

typedef struct {
    options_t   opts;
    child_t     children[NUM_CHILDREN];
    pid_t       self;
    sigset_t    unblocked;        /* the signal mask to restore in children and for pselect */
    bool        shutting_down;
    int64_t     start_ns;
} sup_t;

/* Set by the signal handlers; checked by the main loop. */
static volatile sig_atomic_t stop_requested;

static void on_stop_signal(int signo)
{
    (void)signo;
    stop_requested = 1;
}

/* SIGCHLD only needs to interrupt pselect(); the children are reaped in the loop. */
static void on_child_signal(int signo)
{
    (void)signo;
}

/* Timestamped line on stderr. */
static void sup_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void sup_log(const char *fmt, ...)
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
    fprintf(stderr, "supervisor: %s: %s\n", ts, msg);
}

/* Log `what` and the current errno, then exit with status 1. */
static void die(const char *what)
{
    int saved = errno;
    sup_log("fatal: %s: %s", what, strerror(saved));
    exit(1);
}

static void usage(FILE *to)
{
    fprintf(to,
            "usage: supervisor [--bindir DIR] [--sock PATH] [--log PATH]\n"
            "                  [--interval SECONDS] [--stale SECONDS] [--heartbeat SECONDS]\n"
            "                  [--w1-dir DIR] [--bus DEVICE]\n"
            "  --bindir DIR         where hub, ds18b20_reader and si7021_reader are (default %s)\n"
            "  --sock PATH          hub socket, for the hub and both readers (default %s)\n"
            "  --log PATH           hub log file (hub's own default if not given)\n"
            "  --interval SECONDS   time between readings, for both readers\n"
            "  --stale SECONDS      the hub's stale limit\n"
            "  --heartbeat SECONDS  heartbeat for the supervisor and the hub (default %.0f here)\n"
            "  --w1-dir DIR         1-Wire folder, for ds18b20_reader\n"
            "  --bus DEVICE         I2C bus device, for si7021_reader\n"
            "Options not given are not passed on, so each program keeps its own default.\n",
            DEFAULT_BINDIR, DEFAULT_SOCK, DEFAULT_HEARTBEAT_S);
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

/* Returns 0 to run, 1 if --help was shown, -1 on a bad argument. */
static int parse_args(int argc, char **argv, options_t *opts)
{
    memset(opts, 0, sizeof *opts);
    opts->bindir = DEFAULT_BINDIR;
    opts->sock_path = DEFAULT_SOCK;
    opts->heartbeat_s = DEFAULT_HEARTBEAT_S;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "--help") == 0) {
            usage(stdout);
            return 1;
        }

        bool takes_seconds = strcmp(arg, "--interval") == 0 ||
                             strcmp(arg, "--stale") == 0 ||
                             strcmp(arg, "--heartbeat") == 0;
        bool takes_text = strcmp(arg, "--bindir") == 0 || strcmp(arg, "--sock") == 0 ||
                          strcmp(arg, "--log") == 0 || strcmp(arg, "--w1-dir") == 0 ||
                          strcmp(arg, "--bus") == 0;
        if (!takes_seconds && !takes_text) {
            fprintf(stderr, "supervisor: unknown argument: %s\n", arg);
            return -1;
        }
        if (i + 1 >= argc) {
            fprintf(stderr, "supervisor: %s needs a value\n", arg);
            return -1;
        }
        i++;
        const char *value = argv[i];

        if (takes_seconds) {
            double seconds;
            if (!parse_seconds(value, &seconds)) {
                fprintf(stderr,
                        "supervisor: %s must be a number above 0 and at most %.0f: %s\n",
                        arg, MAX_SECONDS, value);
                return -1;
            }
            if (strcmp(arg, "--interval") == 0) {
                opts->interval = value;
            } else if (strcmp(arg, "--stale") == 0) {
                opts->stale = value;
            } else {
                opts->heartbeat = value;
                opts->heartbeat_s = seconds;
            }
        } else {
            if (value[0] == '\0') {
                fprintf(stderr, "supervisor: %s must not be empty\n", arg);
                return -1;
            }
            if (strcmp(arg, "--sock") == 0) {
                if (!ipc_path_fits(value)) {
                    fprintf(stderr, "supervisor: --sock path is too long: %s\n", value);
                    return -1;
                }
                opts->sock_path = value;
            } else if (strcmp(arg, "--bindir") == 0) {
                opts->bindir = value;
            } else if (strcmp(arg, "--log") == 0) {
                opts->log_path = value;
            } else if (strcmp(arg, "--w1-dir") == 0) {
                opts->w1_dir = value;
            } else {
                opts->bus = value;
            }
        }
    }
    return 0;
}

/* ---- clocks ---- */

static int64_t mono_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        die("clock_gettime(CLOCK_MONOTONIC)");
    }
    return (int64_t)ts.tv_sec * NS_PER_S + ts.tv_nsec;
}

/* Wait until `deadline_ns` or until a signal arrives (SIGCHLD, or a stop). */
static void sleep_until(int64_t deadline_ns, const sigset_t *unblocked)
{
    int64_t left = deadline_ns - mono_ns();
    if (left < 0) {
        left = 0;
    }
    struct timespec ts;
    ts.tv_sec = (time_t)(left / NS_PER_S);
    ts.tv_nsec = (long)(left % NS_PER_S);
    if (pselect(0, NULL, NULL, NULL, &ts, unblocked) < 0 && errno != EINTR) {
        die("pselect");
    }
}

/* ---- children ---- */

/* Add `arg` to the child's argument list. */
static void add_arg(child_t *c, int *n, const char *arg)
{
    if (*n >= MAX_ARGS - 1) {
        sup_log("fatal: too many arguments for %s", c->name);
        exit(1);
    }
    c->argv[*n] = (char *)arg;  /* execv wants non-const; it does not modify them */
    (*n)++;
    c->argv[*n] = NULL;
}

/*
 * Set up the child's path and arguments. Only options that were given are
 * passed on, except the socket, which the hub and both readers must agree
 * on. Returns 0, or -1 if the path does not fit.
 */
static int init_child(child_t *c, const options_t *o, const char *name, int which)
{
    memset(c, 0, sizeof *c);
    c->name = name;
    c->pid = -1;
    backoff_init(&c->backoff);

    int n = snprintf(c->path, sizeof c->path, "%s/%s", o->bindir, name);
    if (n < 0 || (size_t)n >= sizeof c->path) {
        return -1;
    }

    int argc = 0;
    c->argv[0] = NULL;
    add_arg(c, &argc, c->path);
    if (which == CHILD_HUB) {
        add_arg(c, &argc, "--sock");
        add_arg(c, &argc, o->sock_path);
        if (o->log_path != NULL) {
            add_arg(c, &argc, "--log");
            add_arg(c, &argc, o->log_path);
        }
        if (o->stale != NULL) {
            add_arg(c, &argc, "--stale");
            add_arg(c, &argc, o->stale);
        }
        if (o->heartbeat != NULL) {
            add_arg(c, &argc, "--heartbeat");
            add_arg(c, &argc, o->heartbeat);
        }
    } else {
        add_arg(c, &argc, "--hub");
        add_arg(c, &argc, o->sock_path);
        if (o->interval != NULL) {
            add_arg(c, &argc, "--interval");
            add_arg(c, &argc, o->interval);
        }
        if (which == CHILD_DS18B20 && o->w1_dir != NULL) {
            add_arg(c, &argc, "--w1-dir");
            add_arg(c, &argc, o->w1_dir);
        }
        if (which == CHILD_SI7021 && o->bus != NULL) {
            add_arg(c, &argc, "--bus");
            add_arg(c, &argc, o->bus);
        }
    }
    return 0;
}

/* The child's command line as one string, for the log. */
static void command_line(const child_t *c, char *buf, size_t size)
{
    buf[0] = '\0';
    for (int i = 0; c->argv[i] != NULL; i++) {
        if (i > 0) {
            strncat(buf, " ", size - strlen(buf) - 1);
        }
        strncat(buf, c->argv[i], size - strlen(buf) - 1);
    }
}

/*
 * Runs in the forked child: get ready and exec. Never returns. If the exec
 * fails, the child exits with status 127, which the supervisor treats like
 * any other quick death.
 */
static void child_exec(const child_t *c, const sigset_t *unblocked, pid_t supervisor)
{
    /* Its own process group, so a terminal Ctrl-C reaches only the supervisor. */
    if (setpgid(0, 0) != 0) {
        fprintf(stderr, "supervisor: %s: setpgid failed: %s\n", c->name, strerror(errno));
    }

    /* An ignored signal stays ignored across exec; restore the default. */
    struct sigaction dfl;
    memset(&dfl, 0, sizeof dfl);
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    sigaction(SIGPIPE, &dfl, NULL);

#ifdef __linux__
    /*
     * If the supervisor dies, even by SIGKILL, have the kernel send this
     * child SIGTERM, so it does not linger and block the next hub. The
     * setting survives the exec below. If the supervisor died before the
     * call above took effect, there is no one to deliver it, so check that
     * our parent is still the supervisor and give up if it is not.
     */
    if (prctl(PR_SET_PDEATHSIG, SIGTERM) != 0) {
        fprintf(stderr, "supervisor: %s: prctl(PR_SET_PDEATHSIG) failed: %s "
                "(it will not stop if the supervisor is killed)\n",
                c->name, strerror(errno));
    }
    if (getppid() != supervisor) {
        _exit(1);
    }
#else
    (void)supervisor;
#endif

    /* The supervisor blocks its stop signals; the child must not. */
    sigprocmask(SIG_SETMASK, unblocked, NULL);

    execv(c->path, c->argv);
    fprintf(stderr, "supervisor: cannot run %s: %s\n", c->path, strerror(errno));
    _exit(127);
}

/* A short name for common signals, or NULL. */
static const char *signal_name(int sig)
{
    switch (sig) {
    case SIGHUP:  return "SIGHUP";
    case SIGINT:  return "SIGINT";
    case SIGQUIT: return "SIGQUIT";
    case SIGILL:  return "SIGILL";
    case SIGABRT: return "SIGABRT";
    case SIGFPE:  return "SIGFPE";
    case SIGKILL: return "SIGKILL";
    case SIGBUS:  return "SIGBUS";
    case SIGSEGV: return "SIGSEGV";
    case SIGPIPE: return "SIGPIPE";
    case SIGALRM: return "SIGALRM";
    case SIGTERM: return "SIGTERM";
    case SIGUSR1: return "SIGUSR1";
    case SIGUSR2: return "SIGUSR2";
    default:      return NULL;
    }
}

/* How a child ended, from a waitpid() status. */
static void describe_exit(int status, char *buf, size_t size)
{
    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        if (code == 127) {
            snprintf(buf, size, "exited with code 127 (could not exec)");
        } else {
            snprintf(buf, size, "exited with code %d", code);
        }
    } else if (WIFSIGNALED(status)) {
        int sig = WTERMSIG(status);
        const char *name = signal_name(sig);
        if (name != NULL) {
            snprintf(buf, size, "killed by signal %d (%s)", sig, name);
        } else {
            snprintf(buf, size, "killed by signal %d", sig);
        }
    } else {
        snprintf(buf, size, "ended (status 0x%x)", (unsigned)status);
    }
}

/* A child died after `ran_s` seconds: decide when to restart it. */
static void schedule_restart(child_t *c, double ran_s, int64_t now_ns)
{
    double delay_s = backoff_on_death(&c->backoff, ran_s);
    c->restart_pending = true;
    c->restart_at_ns = now_ns + (int64_t)(delay_s * (double)NS_PER_S);
    if (delay_s <= 0.0) {
        sup_log("restarting %s now", c->name);
    } else {
        sup_log("restarting %s in %.0fs (%u quick deaths in a row)", c->name,
                delay_s, c->backoff.quick_deaths);
    }
}

static void start_child(sup_t *s, child_t *c)
{
    char cmd[PATH_LEN * 2];
    command_line(c, cmd, sizeof cmd);

    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) {
        int saved = errno;
        sup_log("cannot start %s: fork failed: %s", c->name, strerror(saved));
        schedule_restart(c, 0.0, mono_ns());  /* a failed start is a death after 0 s */
        return;
    }
    if (pid == 0) {
        child_exec(c, &s->unblocked, s->self);
    }

    char note[32];
    note[0] = '\0';
    if (c->started_once) {
        c->restarts++;
        snprintf(note, sizeof note, ", restart #%u", c->restarts);
    }
    c->started_once = true;
    c->restart_pending = false;
    c->pid = pid;
    c->start_ns = mono_ns();
    sup_log("started %s (pid %d%s): %s", c->name, (int)pid, note, cmd);
}

static child_t *find_child(sup_t *s, pid_t pid)
{
    for (int i = 0; i < NUM_CHILDREN; i++) {
        if (s->children[i].pid == pid) {
            return &s->children[i];
        }
    }
    return NULL;
}

/* Reap every child that has died, however many there are. */
static void reap_children(sup_t *s)
{
    while (true) {
        int status;
        pid_t pid = waitpid(-1, &status, WNOHANG);
        if (pid < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;  /* ECHILD: no children left */
        }
        if (pid == 0) {
            break;  /* the rest are still running */
        }

        int64_t now = mono_ns();
        child_t *c = find_child(s, pid);
        if (c == NULL) {
            sup_log("reaped an unknown child (pid %d)", (int)pid);
            continue;
        }

        double ran_s = (double)(now - c->start_ns) / (double)NS_PER_S;
        char how[96];
        describe_exit(status, how, sizeof how);
        sup_log("%s (pid %d) %s after %.1fs", c->name, (int)pid, how, ran_s);
        c->pid = -1;
        if (s->shutting_down) {
            c->stopped = true;
        } else {
            schedule_restart(c, ran_s, now);
        }
    }
}

/* ---- heartbeat ---- */

/* The process's current memory use, or "n/a" (macOS, or if it cannot be read). */
static void rss_text(pid_t pid, char *buf, size_t size)
{
    snprintf(buf, size, "n/a");
#ifdef __linux__
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/status", (int)pid);
    FILE *f = fopen(path, "r");
    if (f != NULL) {
        char text[8192];
        size_t n = fread(text, 1, sizeof text - 1, f);
        text[n] = '\0';
        fclose(f);
        long kb = hub_parse_vmrss_kb(text);
        if (kb >= 0) {
            snprintf(buf, size, "%ld", kb);
        }
    }
#else
    (void)pid;
#endif
}

static void heartbeat(const sup_t *s, int64_t now_ns, const char *what)
{
    char self_rss[24];
    rss_text(s->self, self_rss, sizeof self_rss);

    char kids[768];
    kids[0] = '\0';
    for (int i = 0; i < NUM_CHILDREN; i++) {
        const child_t *c = &s->children[i];
        char part[224];
        if (c->pid > 0) {
            char rss[24];
            rss_text(c->pid, rss, sizeof rss);
            snprintf(part, sizeof part, " %s[pid=%d alive=1 restarts=%u rss_kb=%s]",
                     c->name, (int)c->pid, c->restarts, rss);
        } else if (c->restart_pending) {
            double in_s = (double)(c->restart_at_ns - now_ns) / (double)NS_PER_S;
            if (in_s < 0.0) {
                in_s = 0.0;
            }
            snprintf(part, sizeof part,
                     " %s[pid=- alive=0 restarts=%u restart_in=%.0fs]", c->name,
                     c->restarts, in_s);
        } else if (c->stopped) {
            snprintf(part, sizeof part, " %s[pid=- alive=0 restarts=%u stopped]",
                     c->name, c->restarts);
        } else {
            snprintf(part, sizeof part, " %s[pid=- alive=0 restarts=%u not_started]",
                     c->name, c->restarts);
        }
        strncat(kids, part, sizeof kids - strlen(kids) - 1);
    }

    sup_log("%s: uptime=%llds pid=%d rss_kb=%s |%s", what,
            (long long)((now_ns - s->start_ns) / NS_PER_S), (int)s->self, self_rss, kids);
}

/* ---- shutdown ---- */

static bool any_running(child_t *const *list, int n)
{
    for (int i = 0; i < n; i++) {
        if (list[i]->pid > 0) {
            return true;
        }
    }
    return false;
}

/* Wait until none of `list` is running, or `deadline_ns`. */
static void wait_for_exit(sup_t *s, child_t *const *list, int n, int64_t deadline_ns)
{
    reap_children(s);
    while (any_running(list, n) && mono_ns() < deadline_ns) {
        sleep_until(deadline_ns, &s->unblocked);
        reap_children(s);
    }
}

/*
 * Stop a group of children: SIGTERM, wait up to STOP_WAIT_S, then SIGKILL
 * whatever is left. Returns false if something is still running at the end.
 */
static bool stop_group(sup_t *s, child_t *const *list, int n)
{
    for (int i = 0; i < n; i++) {
        child_t *c = list[i];
        c->restart_pending = false;
        if (c->pid > 0) {
            sup_log("stopping %s (pid %d) with SIGTERM", c->name, (int)c->pid);
            if (kill(c->pid, SIGTERM) != 0 && errno != ESRCH) {
                sup_log("cannot signal %s: %s", c->name, strerror(errno));
            }
        }
    }
    wait_for_exit(s, list, n, mono_ns() + STOP_WAIT_S * NS_PER_S);

    for (int i = 0; i < n; i++) {
        child_t *c = list[i];
        if (c->pid > 0) {
            sup_log("%s (pid %d) did not stop within %ds: sending SIGKILL",
                    c->name, (int)c->pid, STOP_WAIT_S);
            if (kill(c->pid, SIGKILL) != 0 && errno != ESRCH) {
                sup_log("cannot signal %s: %s", c->name, strerror(errno));
            }
        }
    }
    wait_for_exit(s, list, n, mono_ns() + KILL_WAIT_S * NS_PER_S);

    bool all_stopped = true;
    for (int i = 0; i < n; i++) {
        if (list[i]->pid > 0) {
            sup_log("%s (pid %d) could not be stopped", list[i]->name, (int)list[i]->pid);
            all_stopped = false;
        }
    }
    return all_stopped;
}

/* ---- setup ---- */

static void install_signals(sigset_t *unblocked)
{
    struct sigaction stop;
    memset(&stop, 0, sizeof stop);
    stop.sa_handler = on_stop_signal;
    sigemptyset(&stop.sa_mask);
    if (sigaction(SIGINT, &stop, NULL) != 0) {
        die("sigaction(SIGINT)");
    }
    if (sigaction(SIGTERM, &stop, NULL) != 0) {
        die("sigaction(SIGTERM)");
    }

    struct sigaction chld;
    memset(&chld, 0, sizeof chld);
    chld.sa_handler = on_child_signal;
    chld.sa_flags = SA_NOCLDSTOP;
    sigemptyset(&chld.sa_mask);
    if (sigaction(SIGCHLD, &chld, NULL) != 0) {
        die("sigaction(SIGCHLD)");
    }

    /* A closed stderr should show up as a write error, not kill us. */
    struct sigaction ignore;
    memset(&ignore, 0, sizeof ignore);
    ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    if (sigaction(SIGPIPE, &ignore, NULL) != 0) {
        die("sigaction(SIGPIPE)");
    }

    /* Keep these blocked except inside pselect(), so a signal cannot slip in
     * between checking a flag and going to sleep. */
    sigset_t block;
    sigemptyset(&block);
    sigaddset(&block, SIGINT);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGCHLD);
    if (sigprocmask(SIG_BLOCK, &block, unblocked) != 0) {
        die("sigprocmask");
    }
}

/* True if the hub accepts a connection on the socket right now. A stale
 * socket file left by a dead hub refuses it, so it does not fool this. */
static bool hub_accepting(const char *sock_path)
{
    int fd = ipc_connect(sock_path);
    if (fd < 0) {
        return false;
    }
    close(fd);
    return true;
}

static int run_supervisor(const options_t *opts)
{
    static sup_t sup;
    sup_t *s = &sup;
    s->opts = *opts;
    s->self = getpid();
    s->start_ns = mono_ns();

    static const char *names[NUM_CHILDREN] = { "hub", "ds18b20_reader", "si7021_reader" };
    for (int i = 0; i < NUM_CHILDREN; i++) {
        if (init_child(&s->children[i], opts, names[i], i) != 0) {
            fprintf(stderr, "supervisor: --bindir path is too long: %s\n", opts->bindir);
            return 2;
        }
    }

    sup_log("starting: pid=%d bindir=%s sock=%s heartbeat=%.0fs", (int)s->self,
            opts->bindir, opts->sock_path, opts->heartbeat_s);
    install_signals(&s->unblocked);

    child_t *hub = &s->children[CHILD_HUB];
    start_child(s, hub);

    int64_t heartbeat_ns = (int64_t)(opts->heartbeat_s * (double)NS_PER_S);
    int64_t next_heartbeat = s->start_ns + heartbeat_ns;
    int64_t hub_wait_deadline = s->start_ns + HUB_WAIT_S * NS_PER_S;
    bool readers_started = false;

    while (!stop_requested) {
        int64_t next = next_heartbeat;
        if (!readers_started) {
            int64_t probe_at = mono_ns() + PROBE_POLL_NS;
            if (probe_at < next) {
                next = probe_at;
            }
        }
        for (int i = 0; i < NUM_CHILDREN; i++) {
            if (s->children[i].restart_pending && s->children[i].restart_at_ns < next) {
                next = s->children[i].restart_at_ns;
            }
        }
        sleep_until(next, &s->unblocked);
        if (stop_requested) {
            break;
        }

        reap_children(s);

        int64_t now = mono_ns();
        for (int i = 0; i < NUM_CHILDREN; i++) {
            child_t *c = &s->children[i];
            if (c->restart_pending && now >= c->restart_at_ns) {
                start_child(s, c);
            }
        }

        /* The readers start once the hub accepts connections, or after a
         * bounded wait: they reconnect by themselves, so a slow hub is not
         * a reason to hold them back forever. */
        if (!readers_started) {
            bool ready = hub->pid > 0 && hub_accepting(opts->sock_path);
            if (ready || now >= hub_wait_deadline) {
                if (ready) {
                    sup_log("hub is accepting connections");
                } else {
                    sup_log("hub is not accepting connections after %ds; "
                            "starting the readers anyway", HUB_WAIT_S);
                }
                start_child(s, &s->children[CHILD_DS18B20]);
                start_child(s, &s->children[CHILD_SI7021]);
                readers_started = true;
            }
        }

        if (now >= next_heartbeat) {
            heartbeat(s, now, "heartbeat");
            next_heartbeat = now + heartbeat_ns;
        }
    }

    /* Shutdown: the readers first, then the hub, so the hub sees them go. */
    sup_log("stopping: shutting the children down");
    s->shutting_down = true;
    child_t *readers[2] = { &s->children[CHILD_DS18B20], &s->children[CHILD_SI7021] };
    child_t *hub_only[1] = { hub };
    bool ok = stop_group(s, readers, 2);
    if (!stop_group(s, hub_only, 1)) {
        ok = false;
    }
    heartbeat(s, mono_ns(), "final heartbeat");
    if (ok) {
        sup_log("shutdown: clean");
        return 0;
    }
    sup_log("shutdown: with errors");
    return 1;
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
    return run_supervisor(&opts);
}
