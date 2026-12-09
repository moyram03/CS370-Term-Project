/* Needed for mkdtemp, realpath, gethostname, nanosleep, and sigaction under -std=c17. */
#define _XOPEN_SOURCE 700

/*
 * Storage benchmark for the append-only log (Mechanism D).
 *
 * Stage 4: safety checks, plus measurements of append latency, fsync
 * latency, and fsync after every record compared with fsync after every
 * --batch records, first idle and then with --load-workers busy-loop
 * processes running (1 by default, and never more than 1 on denver).
 * Then recovery time after a SIMULATED incomplete write (the file is
 * truncated mid-record; this is not a real power outage), idle and loaded,
 * with the recovered records checked.
 *
 * Each experiment writes a fresh log in the temp folder, checks afterwards
 * (untimed) that every stored record matches what was written, then
 * deletes the file and confirms it is gone before the next one starts.
 *
 * Safety rules (see CLAUDE.md / the benchmark plan):
 *   - Only temporary files, inside a fresh mkdtemp() folder under --dir.
 *     The folder is removed on normal exit, on errors, and on SIGINT or
 *     SIGTERM (unless --keep). It is NOT removed after kill -9, because
 *     SIGKILL cannot be caught: delete it by hand using the path printed at
 *     startup. There is no option to name a log file, so a real log can
 *     never be opened.
 *   - Refuses to run while any soak-test process (hub, molddet, the
 *     readers, the supervisor) owned by the same user is running. This is
 *     only a precaution, not a guarantee: it checks once, at startup, and
 *     only processes of the same user, matched by name. A soak test started
 *     later, run by another user, or under a different name is not seen.
 *     Running the benchmark only outside the soak test is the actual rule.
 *   - At most 1 CPU-load worker on denver, which is a shared server.
 *   - Refuses if --dir has less than 2x the largest test file free. This
 *     relies on each experiment deleting its log file when it finishes,
 *     before the next experiment starts, so at most one experiment file
 *     exists at a time. Every later stage must keep to that.
 *   - Reports the filesystem actually holding the temp folder, read from
 *     /proc/self/mountinfo and statfs(), rather than assuming it.
 *
 * Exit status: 0 success, 1 runtime failure, 2 bad arguments or a safety
 * refusal, 128+signal if stopped by SIGINT/SIGTERM.
 */

#include "../src/store/applog.h"
#include "bench_stats.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef __linux__
#include <sys/vfs.h>  /* statfs */
#include <sys/prctl.h>  /* PR_SET_PDEATHSIG for the load workers */
#endif

/* ------------------------------------------------------------ settings */

#define DEFAULT_N            990      /* records per experiment (a multiple of 30) */
#define DEFAULT_BATCH        30       /* records per fsync in the batched run */
#define DEFAULT_LOAD_WORKERS 1
#define DEFAULT_RECOVER_REPS 10

#define QUICK_N              120
#define QUICK_RECOVER_REPS   3

#define MAX_N                10000000L
#define MAX_BATCH            1000000L
#define MAX_RECOVER_REPS     1000L

/* Recovery log sizes: 10,000 records, and 30 days at 3 samples per 30 s. */
static const size_t RECOVER_SIZES[] = { 10000, 259200 };
static const size_t QUICK_RECOVER_SIZES[] = { 10000 };

#define TEMP_PREFIX "applog_bench."

typedef struct {
    const char  *dir;            /* parent of the temp folder */
    long         n;
    long         batch;
    long         load_workers;
    long         recover_reps;
    const size_t *recover_sizes;
    size_t       recover_count;
    int          quick;
    int          keep;
    long         hold_s;         /* testing aid: wait after setup */
} options_t;

/* ------------------------------------------------------ signal handling */

static volatile sig_atomic_t stop_signal;

static void on_signal(int sig)
{
    stop_signal = sig;
}

static void install_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;  /* no SA_RESTART: let sleeps return early */
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
}

/* ------------------------------------------------------ argument parsing */

static void usage(FILE *f)
{
    fprintf(f,
        "usage: bench_applog [options]\n"
        "  --dir DIR           parent folder for the temp folder (default $TMPDIR, then /tmp)\n"
        "  -n N                records per experiment (default %d)\n"
        "  --batch B           records per fsync in the batched run (default %d)\n"
        "  --load-workers W    CPU-load workers (default %d; max 1 on denver)\n"
        "  --recover-reps R    repetitions per recovery size (default %d)\n"
        "  --quick             small run: -n %d, --recover-reps %d, recovery size 10000 only\n"
        "  --keep              leave the temp folder in place at the end\n"
        "  --hold S            testing aid: wait S seconds after setup (to try Ctrl-C)\n"
        "  --help              show this help\n"
        "Only temporary files are used. The temp folder is removed on exit,\n"
        "errors, and Ctrl-C/SIGTERM, but not after kill -9.\n",
        DEFAULT_N, DEFAULT_BATCH, DEFAULT_LOAD_WORKERS, DEFAULT_RECOVER_REPS,
        QUICK_N, QUICK_RECOVER_REPS);
}

/* Parse a whole decimal number in [lo, hi]. Returns 0 on success. */
static int parse_long(const char *s, long lo, long hi, long *out)
{
    if (s == NULL || *s == '\0') {
        return -1;
    }
    char *end;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (errno != 0 || *end != '\0' || v < lo || v > hi) {
        return -1;
    }
    *out = v;
    return 0;
}

/* Returns 0 to run, 1 if --help was shown, -1 on a bad argument. */
static int parse_args(int argc, char **argv, options_t *o)
{
    int set_n = 0, set_reps = 0;
    long n = DEFAULT_N, reps = DEFAULT_RECOVER_REPS;

    memset(o, 0, sizeof *o);
    o->batch = DEFAULT_BATCH;
    o->load_workers = DEFAULT_LOAD_WORKERS;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *v = NULL;
        if (i + 1 < argc) {
            v = argv[i + 1];
        }

        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            usage(stdout);
            return 1;
        } else if (strcmp(a, "--quick") == 0) {
            o->quick = 1;
        } else if (strcmp(a, "--keep") == 0) {
            o->keep = 1;
        } else if (strcmp(a, "--dir") == 0) {
            if (v == NULL || *v == '\0') {
                fprintf(stderr, "bench_applog: --dir needs a folder\n");
                return -1;
            }
            o->dir = v;
            i++;
        } else if (strcmp(a, "-n") == 0) {
            if (parse_long(v, 1, MAX_N, &n) != 0) {
                fprintf(stderr, "bench_applog: -n must be 1..%ld\n", MAX_N);
                return -1;
            }
            set_n = 1;
            i++;
        } else if (strcmp(a, "--batch") == 0) {
            if (parse_long(v, 1, MAX_BATCH, &o->batch) != 0) {
                fprintf(stderr, "bench_applog: --batch must be 1..%ld\n", MAX_BATCH);
                return -1;
            }
            i++;
        } else if (strcmp(a, "--load-workers") == 0) {
            if (parse_long(v, 1, LONG_MAX, &o->load_workers) != 0) {
                fprintf(stderr, "bench_applog: --load-workers must be at least 1\n");
                return -1;
            }
            i++;
        } else if (strcmp(a, "--recover-reps") == 0) {
            if (parse_long(v, 1, MAX_RECOVER_REPS, &reps) != 0) {
                fprintf(stderr, "bench_applog: --recover-reps must be 1..%ld\n",
                        MAX_RECOVER_REPS);
                return -1;
            }
            set_reps = 1;
            i++;
        } else if (strcmp(a, "--hold") == 0) {
            if (parse_long(v, 0, 3600, &o->hold_s) != 0) {
                fprintf(stderr, "bench_applog: --hold must be 0..3600 seconds\n");
                return -1;
            }
            i++;
        } else {
            fprintf(stderr, "bench_applog: unknown argument '%s'\n", a);
            usage(stderr);
            return -1;
        }
    }

    /* --quick only changes the defaults; explicit -n / --recover-reps win. */
    if (o->quick) {
        if (!set_n) {
            n = QUICK_N;
        }
        if (!set_reps) {
            reps = QUICK_RECOVER_REPS;
        }
        o->recover_sizes = QUICK_RECOVER_SIZES;
        o->recover_count = sizeof QUICK_RECOVER_SIZES / sizeof QUICK_RECOVER_SIZES[0];
    } else {
        o->recover_sizes = RECOVER_SIZES;
        o->recover_count = sizeof RECOVER_SIZES / sizeof RECOVER_SIZES[0];
    }
    o->n = n;
    o->recover_reps = reps;

    if (o->dir == NULL) {
        const char *t = getenv("TMPDIR");
        if (t != NULL && *t != '\0') {
            o->dir = t;
        } else {
            o->dir = "/tmp";
        }
    }
    return 0;
}

/* ------------------------------------------------------- safety checks */

static const char *const SOAK_PROCESSES[] = {
    "hub", "molddet", "ds18b20_reader", "si7021_reader", "supervisor",
};

/*
 * Look for soak-test processes owned by this user. Returns the number
 * found (each is printed), 0 if none, or -1 if /proc could not be read.
 * A precaution only: one check at startup, same user, by name (see the
 * safety rules at the top of this file).
 */
static int find_soak_processes(void)
{
#ifdef __linux__
    DIR *d = opendir("/proc");
    if (d == NULL) {
        return -1;
    }

    uid_t me = getuid();
    pid_t self = getpid();
    int found = 0;
    struct dirent *e;

    while ((e = readdir(d)) != NULL) {
        const char *name = e->d_name;
        int numeric = (*name != '\0');
        for (const char *p = name; *p != '\0'; p++) {
            if (!isdigit((unsigned char)*p)) {
                numeric = 0;
                break;
            }
        }
        if (!numeric || strlen(name) > 18) {
            continue;
        }
        long pid = strtol(name, NULL, 10);
        if ((pid_t)pid == self) {
            continue;
        }

        char path[64];
        struct stat st;
        snprintf(path, sizeof path, "/proc/%ld", pid);
        if (stat(path, &st) != 0 || st.st_uid != me) {
            continue;  /* gone already, or another user's process */
        }

        snprintf(path, sizeof path, "/proc/%ld/comm", pid);
        FILE *f = fopen(path, "r");
        if (f == NULL) {
            continue;
        }
        char comm[64] = "";
        if (fgets(comm, sizeof comm, f) == NULL) {
            comm[0] = '\0';
        }
        fclose(f);
        comm[strcspn(comm, "\n")] = '\0';

        for (size_t i = 0; i < sizeof SOAK_PROCESSES / sizeof SOAK_PROCESSES[0]; i++) {
            if (strcmp(comm, SOAK_PROCESSES[i]) == 0) {
                fprintf(stderr, "  found %s (pid %ld)\n", comm, pid);
                found++;
            }
        }
    }
    closedir(d);
    return found;
#else
    return 0;
#endif
}

/* ------------------------------------------------- filesystem detection */

typedef struct {
    char fstype[64];   /* from mountinfo, e.g. "ext4"; "" if unknown */
    char source[256];  /* device or server, e.g. "/dev/mmcblk0p2" */
    char mount[512];   /* mount point */
    long magic;        /* statfs f_type; 0 if unknown */
    int  have_magic;
} fsinfo_t;

#ifdef __linux__
/* Undo mountinfo's octal escapes (\040 for a space, and so on) in place. */
static void unescape_octal(char *s)
{
    char *w = s;
    for (char *r = s; *r != '\0'; r++) {
        if (r[0] == '\\' && r[1] >= '0' && r[1] <= '7' && r[2] >= '0' && r[2] <= '7' &&
            r[3] >= '0' && r[3] <= '7') {
            *w++ = (char)(((r[1] - '0') << 6) | ((r[2] - '0') << 3) | (r[3] - '0'));
            r += 3;
        } else {
            *w++ = *r;
        }
    }
    *w = '\0';
}

/* True if mount point `mp` contains `path` (both absolute, no trailing '/'). */
static int mount_contains(const char *mp, const char *path)
{
    size_t len = strlen(mp);
    if (strcmp(mp, "/") == 0) {
        return 1;
    }
    if (strncmp(path, mp, len) != 0) {
        return 0;
    }
    return path[len] == '\0' || path[len] == '/';
}

/*
 * Find the mount holding `path` in /proc/self/mountinfo: the longest mount
 * point that contains it (a later line wins a tie, as it is mounted on top).
 * Line format: id parent maj:min root mountpoint opts [optional...] - fstype source superopts
 */
static void read_mountinfo(const char *path, fsinfo_t *fi)
{
    FILE *f = fopen("/proc/self/mountinfo", "r");
    if (f == NULL) {
        return;
    }

    char *line = NULL;
    size_t cap = 0;
    size_t best = 0;
    int have = 0;

    while (getline(&line, &cap, f) >= 0) {
        line[strcspn(line, "\n")] = '\0';

        char *sep = strstr(line, " - ");
        if (sep == NULL) {
            continue;
        }
        *sep = '\0';
        char *after = sep + 3;

        /* The 5th field before the separator is the mount point. */
        char *save = NULL;
        char *field = strtok_r(line, " ", &save);
        for (int k = 1; k < 5 && field != NULL; k++) {
            field = strtok_r(NULL, " ", &save);
        }
        if (field == NULL) {
            continue;
        }
        char mp[512];
        snprintf(mp, sizeof mp, "%s", field);
        unescape_octal(mp);

        char *save2 = NULL;
        char *fstype = strtok_r(after, " ", &save2);
        char *source = strtok_r(NULL, " ", &save2);
        if (fstype == NULL) {
            continue;
        }

        size_t len = strlen(mp);
        if (mount_contains(mp, path) && (!have || len >= best)) {
            have = 1;
            best = len;
            snprintf(fi->fstype, sizeof fi->fstype, "%s", fstype);
            if (source != NULL) {
                snprintf(fi->source, sizeof fi->source, "%s", source);
                unescape_octal(fi->source);
            } else {
                fi->source[0] = '\0';
            }
            snprintf(fi->mount, sizeof fi->mount, "%s", mp);
        }
    }
    free(line);
    fclose(f);
}
#endif

/* A name for a statfs() magic number, as a cross-check of mountinfo. */
static const char *magic_name(long magic)
{
    switch ((unsigned long)magic & 0xFFFFFFFFul) {
    case 0xEF53ul:     return "ext2/ext3/ext4";
    case 0x01021994ul: return "tmpfs";
    case 0x858458F6ul: return "ramfs";
    case 0x6969ul:     return "nfs";
    case 0x58465342ul: return "xfs";
    case 0x9123683Eul: return "btrfs";
    case 0x4D44ul:     return "vfat/msdos";
    case 0x2011BAB0ul: return "exfat";
    case 0x5346544Eul: return "ntfs";
    case 0x794C7630ul: return "overlayfs";
    case 0x65735546ul: return "fuse";
    case 0xFF534D42ul: return "cifs";
    default:           return "unrecognized";
    }
}

static void detect_fs(const char *path, fsinfo_t *fi)
{
    memset(fi, 0, sizeof *fi);
#ifdef __linux__
    read_mountinfo(path, fi);
    struct statfs sf;
    if (statfs(path, &sf) == 0) {
        fi->magic = (long)sf.f_type;
        fi->have_magic = 1;
    }
#else
    (void)path;
#endif
}

/* Print a warning if fsync on this filesystem does not reach a local disk
 * (in-memory or network filesystems), or if the type is unknown. */
static void warn_fs(const fsinfo_t *fi)
{
    const char *t = fi->fstype;
    if (t[0] == '\0' && fi->have_magic) {
        t = magic_name(fi->magic);
    }
    if (strcmp(t, "tmpfs") == 0 || strcmp(t, "ramfs") == 0) {
        printf("WARNING: %s is in memory; fsync does nothing there, so the timings\n"
               "         will not reflect a disk. Use --dir on a disk-backed folder.\n", t);
    } else if (strncmp(t, "nfs", 3) == 0 || strcmp(t, "cifs") == 0) {
        printf("WARNING: %s is a network filesystem; fsync times measure the network\n"
               "         and server, not a local disk. Use --dir on a local folder.\n", t);
    } else if (t[0] == '\0') {
        printf("WARNING: filesystem type unknown (detection is Linux only).\n");
    }
}

/* ------------------------------------------------------------- cleanup */

/* Remove every entry in our own temp folder, then the folder. */
static int remove_temp_dir(const char *dir)
{
    int rc = 0;
    DIR *d = opendir(dir);
    if (d != NULL) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
                continue;
            }
            char p[PATH_MAX];
            int len = snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
            if (len < 0 || (size_t)len >= sizeof p) {
                /* Never unlink a truncated path: it could name another file. */
                rc = -1;
                errno = ENAMETOOLONG;
                continue;
            }
            if (unlink(p) != 0) {
                rc = -1;
            }
        }
        closedir(d);
    }
    if (rmdir(dir) != 0) {
        rc = -1;
    }
    return rc;
}

/* Sleep up to `seconds`, returning early if a stop signal arrives. */
static void hold(long seconds)
{
    for (long i = 0; i < seconds * 10 && stop_signal == 0; i++) {
        struct timespec ts = { 0, 100L * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
}

/* -------------------------------------------------------- measurements */

/* Test records start at a fixed time (2026-01-01T00:00:00Z) and are 10 s
 * apart, like the real system's 3 samples every 30 s. */
#define SAMPLE_BASE_MS 1767225600000LL
#define SAMPLE_STEP_MS 10000LL

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* The i-th test record. Fully determined by i, so the contents can be
 * checked after the run. All three sensors and an occasional error status
 * appear, and reserved is always zero. */
static void make_sample(size_t i, sample_t *s)
{
    memset(s, 0, sizeof *s);
    s->timestamp_ms = SAMPLE_BASE_MS + (int64_t)i * SAMPLE_STEP_MS;
    s->seq = (uint32_t)i;
    s->sensor = (uint8_t)(1 + i % 3);
    if (i % 97 == 96) {
        s->status = SAMPLE_ERR_READ;
    } else {
        s->status = SAMPLE_OK;
    }
    s->value = 10.0f + (float)(i % 1000) / 8.0f;
}

typedef struct {
    size_t      expect;     /* records that should be in the log */
    size_t      next;       /* index of the next record to check */
    int         bad;
    size_t      bad_index;
    const char *bad_field;
} verify_ctx_t;

static int verify_visit(const sample_t *got, void *vctx)
{
    verify_ctx_t *c = vctx;
    const char *field = NULL;

    if (c->next >= c->expect) {
        field = "extra record past the end";
    } else {
        sample_t want;
        make_sample(c->next, &want);
        if (got->timestamp_ms != want.timestamp_ms) {
            field = "timestamp_ms";
        } else if (got->seq != want.seq) {
            field = "seq";
        } else if (memcmp(&got->value, &want.value, sizeof want.value) != 0) {
            field = "value";
        } else if (got->sensor != want.sensor) {
            field = "sensor";
        } else if (got->status != want.status) {
            field = "status";
        } else {
            for (size_t k = 0; k < sizeof got->reserved; k++) {
                if (got->reserved[k] != 0) {
                    field = "reserved (not zero)";
                    break;
                }
            }
        }
    }

    if (field != NULL) {
        c->bad = 1;
        c->bad_index = c->next;
        c->bad_field = field;
        return 1;
    }
    c->next++;
    return 0;
}

/* Check, untimed, that the log at `path` holds exactly records 0..n-1 of
 * make_sample(), in order, with every field intact. Returns 0 if so. */
static int verify_log(const char *path, size_t n)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        fprintf(stderr, "bench_applog: verify: stat %s: %s\n", path, strerror(errno));
        return -1;
    }
    if ((uint64_t)st.st_size != (uint64_t)n * APPLOG_RECORD_SIZE) {
        fprintf(stderr, "bench_applog: verify: file is %lld bytes, expected %llu\n",
                (long long)st.st_size, (unsigned long long)n * APPLOG_RECORD_SIZE);
        return -1;
    }

    verify_ctx_t c;
    memset(&c, 0, sizeof c);
    c.expect = n;
    int rc = applog_read_all(path, verify_visit, &c);
    if (c.bad) {
        fprintf(stderr, "bench_applog: verify: record %zu is wrong: %s\n",
                c.bad_index, c.bad_field);
        return -1;
    }
    if (rc != 0) {
        fprintf(stderr, "bench_applog: verify: applog_read_all failed: %s\n", strerror(errno));
        return -1;
    }
    if (c.next != n) {
        fprintf(stderr, "bench_applog: verify: read %zu records, expected %zu\n", c.next, n);
        return -1;
    }
    return 0;
}

/* Delete an experiment's log and make sure it is really gone, so only one
 * experiment file ever exists (the free-space check depends on it). */
static int delete_log(const char *path)
{
    if (unlink(path) != 0) {
        fprintf(stderr, "bench_applog: unlink %s: %s\n", path, strerror(errno));
        return -1;
    }
    struct stat st;
    if (lstat(path, &st) == 0 || errno != ENOENT) {
        fprintf(stderr, "bench_applog: %s still exists after unlink\n", path);
        return -1;
    }
    return 0;
}

typedef enum {
    EXP_APPEND_ONLY,  /* appends only; nothing synced during the run */
    EXP_SYNC_EACH,    /* append, then fsync, for every record */
    EXP_SYNC_BATCH    /* fsync after every `batch` records, and once at the end */
} exp_kind_t;

typedef enum { EXP_OK = 0, EXP_FAIL = 1, EXP_STOPPED = 2 } exp_rc_t;

typedef struct {
    stats_t  append;      /* each applog_append */
    stats_t  sync;        /* each applog_sync (none for EXP_APPEND_ONLY) */
    stats_t  combined;    /* append + fsync of one record (EXP_SYNC_EACH only) */
    uint64_t total_ns;    /* first append to last fsync */
    size_t   syncs;
    size_t   final_batch; /* records in the final partial batch, 0 if none */
} exp_result_t;

/*
 * One experiment on a fresh log `<tmpdir>/<name>.log`: write n records,
 * timing each append and each fsync, close, verify the contents, and
 * delete the file. The file is deleted on every path out of here.
 */
static exp_rc_t run_experiment(const char *tmpdir, const char *name, exp_kind_t kind,
                               size_t n, size_t batch, exp_result_t *r)
{
    memset(r, 0, sizeof *r);

    char path[PATH_MAX];
    int len = snprintf(path, sizeof path, "%s/%s.log", tmpdir, name);
    if (len < 0 || (size_t)len >= sizeof path) {
        fprintf(stderr, "bench_applog: experiment path too long\n");
        return EXP_FAIL;
    }
    struct stat st;
    if (lstat(path, &st) == 0 || errno != ENOENT) {
        fprintf(stderr, "bench_applog: %s already exists; refusing to reuse it\n", path);
        return EXP_FAIL;
    }

    size_t max_syncs = 0;
    if (kind == EXP_SYNC_EACH) {
        max_syncs = n;
    } else if (kind == EXP_SYNC_BATCH) {
        max_syncs = n / batch + 1;
    }

    /* n <= MAX_N, so none of these sizes can overflow. +1 avoids malloc(0). */
    uint64_t *append_ns = calloc(n + 1, sizeof *append_ns);
    uint64_t *sync_ns = calloc(max_syncs + 1, sizeof *sync_ns);
    uint64_t *comb_ns = NULL;
    if (kind == EXP_SYNC_EACH) {
        comb_ns = calloc(n + 1, sizeof *comb_ns);
    }
    if (append_ns == NULL || sync_ns == NULL || (kind == EXP_SYNC_EACH && comb_ns == NULL)) {
        fprintf(stderr, "bench_applog: out of memory for %zu timings\n", n);
        free(append_ns);
        free(sync_ns);
        free(comb_ns);
        return EXP_FAIL;
    }

    exp_rc_t rc = EXP_OK;
    applog_recovery_t rec;
    applog_t *log = applog_open(path, &rec);
    if (log == NULL) {
        fprintf(stderr, "bench_applog: applog_open %s: %s\n", path, strerror(errno));
        rc = EXP_FAIL;
    } else if (rec.records_ok != 0 || rec.bytes_truncated != 0) {
        fprintf(stderr, "bench_applog: new log %s was not empty\n", path);
        rc = EXP_FAIL;
    }

    size_t done = 0;
    size_t k = 0;
    uint64_t start = now_ns();
    for (size_t i = 0; rc == EXP_OK && i < n; i++) {
        if (stop_signal != 0) {
            rc = EXP_STOPPED;
            break;
        }
        sample_t s;
        make_sample(i, &s);

        uint64_t t0 = now_ns();
        int a = applog_append(log, &s);
        uint64_t t1 = now_ns();
        if (a != 0) {
            fprintf(stderr, "bench_applog: append %zu: %s\n", i, strerror(errno));
            rc = EXP_FAIL;
            break;
        }
        append_ns[i] = t1 - t0;
        done = i + 1;

        int want_sync = 0;
        if (kind == EXP_SYNC_EACH) {
            want_sync = 1;
        } else if (kind == EXP_SYNC_BATCH && done % batch == 0) {
            want_sync = 1;
        }
        if (want_sync) {
            uint64_t t2 = now_ns();
            int y = applog_sync(log);
            uint64_t t3 = now_ns();
            if (y != 0) {
                fprintf(stderr, "bench_applog: fsync after record %zu: %s\n", i, strerror(errno));
                rc = EXP_FAIL;
                break;
            }
            sync_ns[k++] = t3 - t2;
            if (kind == EXP_SYNC_EACH) {
                comb_ns[i] = t3 - t0;
            }
        }
    }

    /* Batched run: sync the records left over in the last, partial batch,
     * timed and counted, so both strategies end with everything on disk. */
    if (rc == EXP_OK && kind == EXP_SYNC_BATCH && done % batch != 0) {
        r->final_batch = done % batch;
        uint64_t t2 = now_ns();
        int y = applog_sync(log);
        uint64_t t3 = now_ns();
        if (y != 0) {
            fprintf(stderr, "bench_applog: final fsync: %s\n", strerror(errno));
            rc = EXP_FAIL;
        } else {
            sync_ns[k++] = t3 - t2;
        }
    }
    r->total_ns = now_ns() - start;
    r->syncs = k;
    if (rc == EXP_OK && stop_signal != 0) {
        rc = EXP_STOPPED;
    }

    /* Untimed from here. applog_close() fsyncs (the only sync of the
     * append-only run). */
    if (log != NULL && applog_close(log) != 0 && rc == EXP_OK) {
        fprintf(stderr, "bench_applog: applog_close: %s\n", strerror(errno));
        rc = EXP_FAIL;
    }

    if (rc == EXP_OK && verify_log(path, n) != 0) {
        rc = EXP_FAIL;
    }

    if (rc == EXP_OK) {
        if (stats_compute(append_ns, n, &r->append) != 0 ||
            stats_compute(sync_ns, k, &r->sync) != 0 ||
            (kind == EXP_SYNC_EACH && stats_compute(comb_ns, n, &r->combined) != 0)) {
            fprintf(stderr, "bench_applog: stats: %s\n", strerror(errno));
            rc = EXP_FAIL;
        }
    }

    /* Delete the file whatever happened, if it was created. */
    if (lstat(path, &st) == 0) {
        if (delete_log(path) != 0 && rc == EXP_OK) {
            rc = EXP_FAIL;
        }
    }

    free(append_ns);
    free(sync_ns);
    free(comb_ns);
    return rc;
}

static void print_totals(const exp_result_t *r, size_t n)
{
    double total_ms = (double)r->total_ns / 1e6;
    double per_rec_us = (double)r->total_ns / 1e3 / (double)n;
    printf("total %.2f ms for %zu records: %.1f us per record", total_ms, n, per_rec_us);
    if (r->total_ns > 0) {
        printf(", %.0f records/s", (double)n * 1e9 / (double)r->total_ns);
    }
    printf("\n");
}

/*
 * The three experiments, one after another, each on its own fresh file
 * that is verified and deleted before the next starts. `cond` labels the
 * run ("idle" or the CPU-load label). If `out` is not NULL, the three
 * results (append only, every record, every batch) are copied into it.
 * Returns 0, 1 on failure, or 2 if stopped by a signal.
 */
static int run_measurements(const char *tmpdir, const char *cond, size_t n, size_t batch,
                            exp_result_t out[3])
{
    exp_result_t ra, re, rb;
    exp_rc_t rc;
    char label[64];

    printf("\n--- %s: append only (%zu records, no fsync during the run) ---\n", cond, n);
    rc = run_experiment(tmpdir, "append_only", EXP_APPEND_ONLY, n, batch, &ra);
    if (rc != EXP_OK) {
        return (int)rc;
    }
    stats_print_header(stdout);
    stats_print_row(stdout, "append", &ra.append);
    print_totals(&ra, n);
    printf("verified %zu records (every field and reserved bytes); file deleted\n", n);
    printf("note: the data is only in the OS cache here; applog_close() syncs it, untimed.\n");
    fflush(stdout);

    printf("\n--- %s: fsync after every record (%zu records) ---\n", cond, n);
    rc = run_experiment(tmpdir, "sync_each", EXP_SYNC_EACH, n, batch, &re);
    if (rc != EXP_OK) {
        return (int)rc;
    }
    stats_print_header(stdout);
    stats_print_row(stdout, "append", &re.append);
    stats_print_row(stdout, "fsync", &re.sync);
    stats_print_row(stdout, "append + fsync", &re.combined);
    print_totals(&re, n);
    printf("fsyncs: %zu\n", re.syncs);
    printf("verified %zu records (every field and reserved bytes); file deleted\n", n);
    fflush(stdout);

    printf("\n--- %s: fsync after every %zu records (%zu records) ---\n", cond, batch, n);
    snprintf(label, sizeof label, "sync_every_%zu", batch);
    rc = run_experiment(tmpdir, label, EXP_SYNC_BATCH, n, batch, &rb);
    if (rc != EXP_OK) {
        return (int)rc;
    }
    stats_print_header(stdout);
    stats_print_row(stdout, "append", &rb.append);
    stats_print_row(stdout, "fsync", &rb.sync);
    print_totals(&rb, n);
    if (rb.final_batch > 0) {
        printf("fsyncs: %zu (the last one covers the final %zu records; timed and counted)\n",
               rb.syncs, rb.final_batch);
    } else {
        printf("fsyncs: %zu (n is a multiple of %zu, so no partial batch was left)\n",
               rb.syncs, batch);
    }
    printf("verified %zu records (every field and reserved bytes); file deleted\n", n);
    fflush(stdout);

    printf("\n--- %s: summary (all records on disk at the end of both fsync runs) ---\n", cond);
    printf("%-28s %7s %12s %12s %12s\n", "strategy", "fsyncs", "total ms", "us/record",
           "records/s");
    const exp_result_t *rows[3] = { &ra, &re, &rb };
    char names[3][64];
    snprintf(names[0], sizeof names[0], "append only (no fsync)");
    snprintf(names[1], sizeof names[1], "fsync every record");
    snprintf(names[2], sizeof names[2], "fsync every %zu", batch);
    for (int i = 0; i < 3; i++) {
        double rps = 0.0;
        if (rows[i]->total_ns > 0) {
            rps = (double)n * 1e9 / (double)rows[i]->total_ns;
        }
        printf("%-28s %7zu %12.2f %12.1f %12.0f\n", names[i], rows[i]->syncs,
               (double)rows[i]->total_ns / 1e6,
               (double)rows[i]->total_ns / 1e3 / (double)n, rps);
    }
    if (rb.total_ns > 0) {
        printf("fsync every %zu is %.1fx faster per record than fsync every record\n",
               batch, (double)re.total_ns / (double)rb.total_ns);
    }
    fflush(stdout);
    if (out != NULL) {
        out[0] = ra;
        out[1] = re;
        out[2] = rb;
    }
    return 0;
}

/* ------------------------------------------------------------ recovery */

/*
 * Recovery time after a SIMULATED incomplete write. This is not a real
 * power outage: a complete record is appended and then the file is
 * truncated 16 bytes short with truncate(), leaving half a record at the
 * end, which is what a write cut off mid-record looks like on disk. A real
 * power cut can also lose cached data or damage other blocks; that is not
 * tested here. The page cache is warm (the file was just written), so this
 * measures the scan, CRC checks, ftruncate and fsyncs in applog_open(), not
 * cold reads from the disk; dropping the cache needs root.
 */

#define RECOVER_CUT_BYTES 16  /* half a record is left at the end */
#define MAX_RECOVER_SIZES 8

typedef struct {
    size_t  k;       /* good records in the log */
    stats_t open;    /* applog_open() time, recovery included */
} rec_result_t;

/* Build a clean log of records 0..k-1 at `path` (untimed). */
static int build_log(const char *path, size_t k)
{
    applog_recovery_t rec;
    applog_t *log = applog_open(path, &rec);
    if (log == NULL) {
        fprintf(stderr, "bench_applog: applog_open %s: %s\n", path, strerror(errno));
        return -1;
    }
    for (size_t i = 0; i < k; i++) {
        sample_t s;
        make_sample(i, &s);
        if (applog_append(log, &s) != 0) {
            fprintf(stderr, "bench_applog: build append %zu: %s\n", i, strerror(errno));
            applog_close(log);
            return -1;
        }
    }
    if (applog_close(log) != 0) {
        fprintf(stderr, "bench_applog: build close: %s\n", strerror(errno));
        return -1;
    }
    return 0;
}

/* Append record k to the clean log of k records, then cut the file
 * RECOVER_CUT_BYTES short, so it ends in an incomplete record (untimed). */
static int simulate_cut(const char *path, size_t k)
{
    applog_recovery_t rec;
    applog_t *log = applog_open(path, &rec);
    if (log == NULL) {
        fprintf(stderr, "bench_applog: applog_open %s: %s\n", path, strerror(errno));
        return -1;
    }
    if (rec.records_ok != k || rec.bytes_truncated != 0) {
        fprintf(stderr, "bench_applog: log was not clean before the cut "
                        "(%zu records, %zu bytes truncated)\n",
                rec.records_ok, rec.bytes_truncated);
        applog_close(log);
        return -1;
    }
    sample_t s;
    make_sample(k, &s);
    if (applog_append(log, &s) != 0) {
        fprintf(stderr, "bench_applog: append before cut: %s\n", strerror(errno));
        applog_close(log);
        return -1;
    }
    if (applog_close(log) != 0) {
        fprintf(stderr, "bench_applog: close before cut: %s\n", strerror(errno));
        return -1;
    }

    off_t cut = (off_t)((uint64_t)(k + 1) * APPLOG_RECORD_SIZE - RECOVER_CUT_BYTES);
    if (truncate(path, cut) != 0) {
        fprintf(stderr, "bench_applog: truncate: %s\n", strerror(errno));
        return -1;
    }
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size != cut) {
        fprintf(stderr, "bench_applog: file is not %lld bytes after the cut\n", (long long)cut);
        return -1;
    }
    return 0;
}

/*
 * For one log size k: build the log, then `reps` times cut it, time
 * applog_open(), and check (untimed) the recovery report, the file size,
 * and every recovered record. The file is deleted before returning, on
 * every path. Returns EXP_OK, EXP_FAIL, or EXP_STOPPED.
 */
static exp_rc_t run_recovery_size(const char *tmpdir, size_t k, size_t reps, rec_result_t *r)
{
    memset(r, 0, sizeof *r);
    r->k = k;

    char path[PATH_MAX];
    int len = snprintf(path, sizeof path, "%s/recover_%zu.log", tmpdir, k);
    if (len < 0 || (size_t)len >= sizeof path) {
        fprintf(stderr, "bench_applog: recovery path too long\n");
        return EXP_FAIL;
    }
    struct stat st;
    if (lstat(path, &st) == 0 || errno != ENOENT) {
        fprintf(stderr, "bench_applog: %s already exists; refusing to reuse it\n", path);
        return EXP_FAIL;
    }

    uint64_t *open_ns = calloc(reps + 1, sizeof *open_ns);
    if (open_ns == NULL) {
        fprintf(stderr, "bench_applog: out of memory\n");
        return EXP_FAIL;
    }

    exp_rc_t rc = EXP_OK;
    if (build_log(path, k) != 0) {
        rc = EXP_FAIL;
    }

    size_t done = 0;
    for (size_t rep = 0; rc == EXP_OK && rep < reps; rep++) {
        if (stop_signal != 0) {
            rc = EXP_STOPPED;
            break;
        }
        if (simulate_cut(path, k) != 0) {
            rc = EXP_FAIL;
            break;
        }

        applog_recovery_t rec;
        uint64_t t0 = now_ns();
        applog_t *log = applog_open(path, &rec);
        uint64_t t1 = now_ns();
        if (log == NULL) {
            fprintf(stderr, "bench_applog: recovery open: %s\n", strerror(errno));
            rc = EXP_FAIL;
            break;
        }
        if (applog_close(log) != 0) {
            fprintf(stderr, "bench_applog: close after recovery: %s\n", strerror(errno));
            rc = EXP_FAIL;
            break;
        }
        open_ns[rep] = t1 - t0;
        done = rep + 1;

        /* Untimed checks: the report, then the size and contents. */
        if (rec.records_ok != k) {
            fprintf(stderr, "bench_applog: recovery rep %zu kept %zu records, expected %zu\n",
                    rep, rec.records_ok, k);
            rc = EXP_FAIL;
            break;
        }
        if (rec.bytes_truncated != APPLOG_RECORD_SIZE - RECOVER_CUT_BYTES) {
            fprintf(stderr, "bench_applog: recovery rep %zu truncated %zu bytes, expected %d\n",
                    rep, rec.bytes_truncated, APPLOG_RECORD_SIZE - RECOVER_CUT_BYTES);
            rc = EXP_FAIL;
            break;
        }
        if (verify_log(path, k) != 0) {
            fprintf(stderr, "bench_applog: recovery rep %zu: recovered contents are wrong\n", rep);
            rc = EXP_FAIL;
            break;
        }
    }
    if (rc == EXP_OK && stop_signal != 0) {
        rc = EXP_STOPPED;
    }
    if (rc == EXP_OK && stats_compute(open_ns, done, &r->open) != 0) {
        fprintf(stderr, "bench_applog: stats: %s\n", strerror(errno));
        rc = EXP_FAIL;
    }

    /* Delete this size's log before the next size is built. */
    if (lstat(path, &st) == 0) {
        if (delete_log(path) != 0 && rc == EXP_OK) {
            rc = EXP_FAIL;
        }
    }
    free(open_ns);
    return rc;
}

/* Every recovery size for one condition. Returns 0, 1, or 2 (signal). */
static int run_recovery(const char *tmpdir, const char *cond, const size_t *sizes,
                        size_t count, size_t reps, rec_result_t out[])
{
    printf("\n--- %s: recovery after a SIMULATED incomplete write ---\n", cond);
    printf("(file truncated mid-record, %d of %d bytes of the last record left;\n"
           " NOT a real power outage; warm page cache)\n",
           APPLOG_RECORD_SIZE - RECOVER_CUT_BYTES, APPLOG_RECORD_SIZE);
    fflush(stdout);
    for (size_t i = 0; i < count; i++) {
        exp_rc_t rc = run_recovery_size(tmpdir, sizes[i], reps, &out[i]);
        if (rc != EXP_OK) {
            return (int)rc;
        }
        char label[64];
        snprintf(label, sizeof label, "applog_open, %zu records", sizes[i]);
        if (i == 0) {
            stats_print_header(stdout);
        }
        stats_print_row(stdout, label, &out[i].open);
    }
    for (size_t i = 0; i < count; i++) {
        double mb = (double)out[i].k * APPLOG_RECORD_SIZE / (1024.0 * 1024.0);
        printf("%zu records (%.1f MiB): median %.2f ms", out[i].k, mb,
               (double)out[i].open.median / 1e6);
        if (out[i].open.median > 0) {
            printf(", %.0f MiB/s", mb * 1e9 / (double)out[i].open.median);
        }
        printf("\n");
    }
    printf("each rep: records_ok == K, bytes_truncated == %d, size == K x %d,\n"
           "and every recovered record verified; each log deleted after its size\n",
           APPLOG_RECORD_SIZE - RECOVER_CUT_BYTES, APPLOG_RECORD_SIZE);
    fflush(stdout);
    return 0;
}

/* ------------------------------------------------------------ CPU load */

/*
 * Load workers are forked busy loops: no files, no output, nothing but CPU.
 * They exist only during the loaded run and are killed and reaped right
 * after it, on every path (success, failure, Ctrl-C/SIGTERM). On Linux each
 * worker also asks the kernel for SIGKILL when the benchmark dies
 * (PR_SET_PDEATHSIG), so even kill -9 of the benchmark does not leave
 * workers spinning. (The temp folder is still left after kill -9.)
 */

#define LOAD_SETTLE_MS 200  /* let the workers get scheduled before timing */

static pid_t load_pids[64];
static size_t load_count;

static void worker_main(pid_t parent)
{
    /* Default actions, so a terminal Ctrl-C to the process group kills a
     * worker at once instead of running the benchmark's handler. */
    signal(SIGINT, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
#ifdef __linux__
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0) {
        _exit(1);
    }
#endif
    if (getppid() != parent) {
        _exit(1);  /* the benchmark already died before prctl took effect */
    }
    volatile uint64_t spin = 0;
    for (;;) {
        spin++;
    }
}

/* Kill and reap every worker. Safe to call when none are running.
 * A slot of 0 is a worker already reaped by load_all_alive() (never pass 0
 * to kill(): that would signal the whole process group). Returns the
 * number of workers that are gone. */
static size_t load_stop(void)
{
    size_t reaped = 0;
    for (size_t i = 0; i < load_count; i++) {
        if (load_pids[i] > 0) {
            kill(load_pids[i], SIGKILL);
        }
    }
    for (size_t i = 0; i < load_count; i++) {
        if (load_pids[i] <= 0) {
            reaped++;
            continue;
        }
        pid_t w;
        do {
            w = waitpid(load_pids[i], NULL, 0);
        } while (w < 0 && errno == EINTR);
        if (w == load_pids[i]) {
            reaped++;
        }
    }
    load_count = 0;
    return reaped;
}

/* Start `workers` busy-loop workers. Returns 0, or -1 (none left running). */
static int load_start(long workers)
{
    if (workers < 1 || (size_t)workers > sizeof load_pids / sizeof load_pids[0]) {
        fprintf(stderr, "bench_applog: load workers must be 1..%zu\n",
                sizeof load_pids / sizeof load_pids[0]);
        return -1;
    }
    pid_t parent = getpid();
    fflush(stdout);
    fflush(stderr);
    for (long i = 0; i < workers; i++) {
        pid_t pid = fork();
        if (pid < 0) {
            fprintf(stderr, "bench_applog: fork load worker: %s\n", strerror(errno));
            load_stop();
            return -1;
        }
        if (pid == 0) {
            worker_main(parent);
            _exit(1);  /* not reached */
        }
        load_pids[load_count++] = pid;
    }
    struct timespec ts = { 0, LOAD_SETTLE_MS * 1000L * 1000L };
    nanosleep(&ts, NULL);
    return 0;
}

/* True if every worker is still running (none exited or was killed early). */
static int load_all_alive(void)
{
    int alive = 1;
    for (size_t i = 0; i < load_count; i++) {
        if (load_pids[i] <= 0) {
            alive = 0;
            continue;
        }
        pid_t w = waitpid(load_pids[i], NULL, WNOHANG);
        if (w == load_pids[i]) {
            load_pids[i] = 0;  /* reaped here; load_stop() skips it */
            alive = 0;
        } else if (w != 0) {
            alive = 0;
        }
    }
    return alive;
}

static void compare_row(const char *label, double idle, double load)
{
    printf("%-36s %12.1f %12.1f", label, idle, load);
    if (idle > 0.0) {
        printf(" %10.2fx", load / idle);
    }
    printf("\n");
}

/* Idle and loaded results side by side (times in microseconds). */
static void print_comparison(const char *load_label, size_t n, size_t batch,
                             const exp_result_t idle[3], const exp_result_t load[3])
{
    char lb[64];
    printf("\n--- idle vs %s (microseconds) ---\n", load_label);
    printf("%-36s %12s %12s %11s\n", "measurement", "idle", "load", "load/idle");

    compare_row("append only: append median", (double)idle[0].append.median / 1e3,
                (double)load[0].append.median / 1e3);
    compare_row("append only: append p99", (double)idle[0].append.p99 / 1e3,
                (double)load[0].append.p99 / 1e3);
    compare_row("every record: append median", (double)idle[1].append.median / 1e3,
                (double)load[1].append.median / 1e3);
    compare_row("every record: fsync median", (double)idle[1].sync.median / 1e3,
                (double)load[1].sync.median / 1e3);
    compare_row("every record: fsync p99", (double)idle[1].sync.p99 / 1e3,
                (double)load[1].sync.p99 / 1e3);
    compare_row("every record: cost per record", (double)idle[1].total_ns / 1e3 / (double)n,
                (double)load[1].total_ns / 1e3 / (double)n);
    snprintf(lb, sizeof lb, "every %zu: append median", batch);
    compare_row(lb, (double)idle[2].append.median / 1e3, (double)load[2].append.median / 1e3);
    snprintf(lb, sizeof lb, "every %zu: fsync median", batch);
    compare_row(lb, (double)idle[2].sync.median / 1e3, (double)load[2].sync.median / 1e3);
    snprintf(lb, sizeof lb, "every %zu: fsync p99", batch);
    compare_row(lb, (double)idle[2].sync.p99 / 1e3, (double)load[2].sync.p99 / 1e3);
    snprintf(lb, sizeof lb, "every %zu: cost per record", batch);
    compare_row(lb, (double)idle[2].total_ns / 1e3 / (double)n,
                (double)load[2].total_ns / 1e3 / (double)n);
    fflush(stdout);
}

/* Idle and loaded recovery times side by side (milliseconds). */
static void print_recovery_comparison(const char *load_label, size_t count,
                                      const rec_result_t idle[], const rec_result_t load[])
{
    char lb[64];
    printf("\n--- recovery: idle vs %s (milliseconds) ---\n", load_label);
    printf("%-36s %12s %12s %11s\n", "measurement", "idle", "load", "load/idle");
    for (size_t i = 0; i < count; i++) {
        snprintf(lb, sizeof lb, "recover %zu records: median", idle[i].k);
        compare_row(lb, (double)idle[i].open.median / 1e6, (double)load[i].open.median / 1e6);
        snprintf(lb, sizeof lb, "recover %zu records: p99", idle[i].k);
        compare_row(lb, (double)idle[i].open.p99 / 1e6, (double)load[i].open.p99 / 1e6);
    }
    fflush(stdout);
}

/*
 * The idle run, then the same experiments with the load workers running,
 * then the side-by-side tables. Each condition runs the append/fsync
 * experiments and then the recovery sizes. Workers are always stopped
 * before return. Returns 0, 1 on failure, or 2 if stopped by a signal.
 */
static int run_idle_and_loaded(const char *tmpdir, size_t n, size_t batch, long workers,
                               const size_t *rsizes, size_t rcount, size_t reps)
{
    exp_result_t idle[3], load[3];
    rec_result_t ridle[MAX_RECOVER_SIZES], rload[MAX_RECOVER_SIZES];
    char label[64];

    if (rcount > MAX_RECOVER_SIZES) {
        fprintf(stderr, "bench_applog: too many recovery sizes\n");
        return 1;
    }

    int m = run_measurements(tmpdir, "idle", n, batch, idle);
    if (m == 0 && stop_signal == 0) {
        m = run_recovery(tmpdir, "idle", rsizes, rcount, reps, ridle);
    }
    if (m != 0) {
        return m;
    }
    if (stop_signal != 0) {
        return 2;
    }

    if (workers == 1) {
        snprintf(label, sizeof label, "load (1 worker)");
    } else {
        snprintf(label, sizeof label, "load (%ld workers)", workers);
    }
    printf("\n=== CPU load: starting %ld busy-loop worker(s), no file I/O ===\n", workers);
    if (load_start(workers) != 0) {
        return 1;
    }
    printf("load workers:");
    for (size_t i = 0; i < load_count; i++) {
        printf(" %ld", (long)load_pids[i]);
    }
    printf(" (benchmark pid %ld)\n", (long)getpid());
#ifndef __linux__
    printf("note: PR_SET_PDEATHSIG is Linux only; after kill -9 of the benchmark,\n"
           "      kill the workers above by hand\n");
#endif

    m = run_measurements(tmpdir, label, n, batch, load);
    if (m == 0 && stop_signal == 0) {
        m = run_recovery(tmpdir, label, rsizes, rcount, reps, rload);
    }

    int alive = load_all_alive();
    size_t started = load_count;
    size_t reaped = load_stop();
    printf("load workers stopped: %zu of %zu reaped\n", reaped, started);
    fflush(stdout);
    if (m != 0) {
        return m;
    }
    if (!alive) {
        fprintf(stderr, "bench_applog: a load worker exited during the loaded run; "
                        "the loaded numbers are not valid\n");
        return 1;
    }
    if (reaped != started) {
        fprintf(stderr, "bench_applog: could not reap every load worker\n");
        return 1;
    }

    print_comparison(label, n, batch, idle, load);
    print_recovery_comparison(label, rcount, ridle, rload);
    return 0;
}

/* ---------------------------------------------------------------- main */

int main(int argc, char **argv)
{
    options_t o;
    int pa = parse_args(argc, argv, &o);
    if (pa == 1) {
        return 0;
    }
    if (pa != 0) {
        return 2;
    }

    char host[256] = "unknown";
    if (gethostname(host, sizeof host) != 0) {
        snprintf(host, sizeof host, "unknown");
    }
    host[sizeof host - 1] = '\0';

    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    if (cpus < 1) {
        cpus = 1;
    }

    /* Load-worker limits: never more than the CPUs, and only 1 on denver. */
    if (strncmp(host, "denver", 6) == 0 && o.load_workers > 1) {
        fprintf(stderr, "bench_applog: denver is shared: max 1 load worker\n");
        return 2;
    }
    if (o.load_workers > cpus) {
        fprintf(stderr, "bench_applog: --load-workers %ld is more than the %ld online CPUs\n",
                o.load_workers, cpus);
        return 2;
    }

    /* Never run alongside the soak test. Checked before creating anything. */
#ifdef __linux__
    int soak = find_soak_processes();
    if (soak < 0) {
        fprintf(stderr, "bench_applog: cannot read /proc to check for the soak test; refusing\n");
        return 2;
    }
    if (soak > 0) {
        fprintf(stderr, "bench_applog: the soak test appears to be running; "
                        "run the benchmark before or after it\n");
        return 2;
    }
#else
    printf("note: soak-test process check is Linux only; skipped\n");
#endif

    /* --dir must be an existing folder. */
    char dir_real[PATH_MAX];
    struct stat dst;
    if (realpath(o.dir, dir_real) == NULL || stat(dir_real, &dst) != 0 || !S_ISDIR(dst.st_mode)) {
        fprintf(stderr, "bench_applog: --dir %s is not an existing folder\n", o.dir);
        return 2;
    }

    /* Free space: at least 2x the largest file any experiment will write.
     * Valid only because each experiment deletes its file before the next
     * one starts (see the safety rules at the top). */
    size_t largest_records = (size_t)o.n;
    for (size_t i = 0; i < o.recover_count; i++) {
        if (o.recover_sizes[i] + 1 > largest_records) {
            largest_records = o.recover_sizes[i] + 1;  /* +1: the record cut short */
        }
    }
    uint64_t largest = (uint64_t)largest_records * APPLOG_RECORD_SIZE;
    struct statvfs vs;
    if (statvfs(dir_real, &vs) != 0) {
        fprintf(stderr, "bench_applog: statvfs %s: %s\n", dir_real, strerror(errno));
        return 2;
    }
    uint64_t avail = (uint64_t)vs.f_bavail * (uint64_t)vs.f_frsize;
    if (avail < 2 * largest) {
        fprintf(stderr, "bench_applog: only %llu bytes free in %s, need at least %llu\n",
                (unsigned long long)avail, dir_real, (unsigned long long)(2 * largest));
        return 2;
    }

    /* Our own private temp folder; every file the benchmark writes goes here. */
    char tmpdir[PATH_MAX];
    if ((size_t)snprintf(tmpdir, sizeof tmpdir, "%s/" TEMP_PREFIX "XXXXXX", dir_real)
            >= sizeof tmpdir) {
        fprintf(stderr, "bench_applog: --dir path is too long\n");
        return 2;
    }
    install_signals();
    if (mkdtemp(tmpdir) == NULL) {
        fprintf(stderr, "bench_applog: mkdtemp in %s: %s\n", dir_real, strerror(errno));
        return 1;
    }

    int status = 0;

    fsinfo_t fi;
    detect_fs(tmpdir, &fi);

    struct utsname un;
    char unbuf[3 * sizeof un.release + 8] = "unknown";
    if (uname(&un) == 0) {
        snprintf(unbuf, sizeof unbuf, "%s %s %s", un.sysname, un.release, un.machine);
    }

    printf("=== applog storage benchmark ===\n");
    printf("host:        %s (%s), %ld online CPUs\n", host, unbuf, cpus);
    printf("temp folder: %s\n", tmpdir);
    if (o.keep) {
        printf("             (--keep: left in place at exit)\n");
    } else {
        printf("             (removed at exit and on Ctrl-C/SIGTERM; NOT after kill -9)\n");
    }
    if (fi.fstype[0] != '\0') {
        printf("filesystem:  %s on %s (mounted at %s)\n", fi.fstype, fi.source, fi.mount);
    } else {
        printf("filesystem:  unknown from mountinfo\n");
    }
    if (fi.have_magic) {
        printf("statfs:      magic 0x%lX (%s)\n",
               (unsigned long)fi.magic & 0xFFFFFFFFul, magic_name(fi.magic));
    }
    printf("free space:  %.1f MiB (need %.1f MiB)\n",
           (double)avail / (1024.0 * 1024.0), (double)(2 * largest) / (1024.0 * 1024.0));
    warn_fs(&fi);
    printf("settings:    n=%ld batch=%ld load-workers=%ld recover-reps=%ld recover-sizes=",
           o.n, o.batch, o.load_workers, o.recover_reps);
    for (size_t i = 0; i < o.recover_count; i++) {
        if (i > 0) {
            printf(",");
        }
        printf("%zu", o.recover_sizes[i]);
    }
    if (o.quick) {
        printf(" (quick)");
    }
    printf("\n");
    printf("timing:      CLOCK_MONOTONIC per operation; contents checked after each\n"
           "             experiment (untimed); each file deleted before the next starts\n");
    fflush(stdout);

    if (o.hold_s > 0) {
        printf("holding %ld s (Ctrl-C to test cleanup)...\n", o.hold_s);
        fflush(stdout);
        hold(o.hold_s);
    }

    if (stop_signal == 0) {
        int m = run_idle_and_loaded(tmpdir, (size_t)o.n, (size_t)o.batch, o.load_workers,
                                    o.recover_sizes, o.recover_count, (size_t)o.recover_reps);
        if (m == 1) {
            fprintf(stderr, "bench_applog: measurement failed\n");
            status = 1;
        }
    }

    if (stop_signal != 0) {
        printf("stopped by signal %d\n", (int)stop_signal);
        status = 128 + (int)stop_signal;
    }

    if (o.keep) {
        printf("kept temp folder: %s\n", tmpdir);
    } else if (remove_temp_dir(tmpdir) != 0) {
        fprintf(stderr, "bench_applog: could not fully remove %s: %s\n", tmpdir, strerror(errno));
        if (status == 0) {
            status = 1;
        }
    } else {
        printf("removed temp folder\n");
    }
    return status;
}
