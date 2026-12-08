/* Needed for mkdtemp, realpath, gethostname, nanosleep, and sigaction under -std=c17. */
#define _XOPEN_SOURCE 700

/*
 * Storage benchmark for the append-only log (Mechanism D).
 *
 * Stage 2: skeleton and safety checks only; no measurements yet.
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
#include <time.h>
#include <unistd.h>

#ifdef __linux__
#include <sys/vfs.h>  /* statfs */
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
    printf("(measurements are added in later stages)\n");
    fflush(stdout);

    if (o.hold_s > 0) {
        printf("holding %ld s (Ctrl-C to test cleanup)...\n", o.hold_s);
        fflush(stdout);
        hold(o.hold_s);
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
