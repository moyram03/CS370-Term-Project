/* Needed for mkdtemp, pwrite, ftruncate, and setrlimit under -std=c17. */
#define _XOPEN_SOURCE 700

#include "../src/store/applog.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * Tests for the append-only log (Mechanism D). Each test uses its own log
 * file inside a fresh temporary directory. CHECK() reports a failure and
 * keeps going, so one run shows every problem. Exit status is 0 only if
 * every check passed.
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

static char tmpdir[] = "/tmp/test_applog.XXXXXX";
static char path[256];

/* Point `path` at a log file for one test, removing any leftover copy. */
static void use_log(const char *name)
{
    snprintf(path, sizeof path, "%s/%s.log", tmpdir, name);
    unlink(path);
}

static sample_t make_sample(uint32_t seq)
{
    sample_t s;
    memset(&s, 0, sizeof s);
    s.timestamp_ms = 1700000000000LL + (int64_t)seq * 30000;  /* 30 s apart */
    s.seq = seq;
    s.value = 40.0f + (float)seq;
    s.sensor = (seq % 2 == 0) ? SENSOR_SI7021_HUMIDITY : SENSOR_DS18B20_TEMP;
    s.status = SAMPLE_OK;
    return s;
}

static int same_sample(const sample_t *a, const sample_t *b)
{
    return a->timestamp_ms == b->timestamp_ms && a->seq == b->seq &&
           a->value == b->value && a->sensor == b->sensor &&
           a->status == b->status;
}

/* Create a fresh log holding records with seq 0..n-1. */
static void write_records(uint32_t n)
{
    applog_t *log = applog_open(path, NULL);
    CHECK(log != NULL);
    for (uint32_t i = 0; i < n; i++) {
        sample_t s = make_sample(i);
        CHECK(applog_append(log, &s) == 0);
    }
    CHECK(applog_close(log) == 0);
}

static off_t file_size(void)
{
    struct stat st;
    return stat(path, &st) == 0 ? st.st_size : -1;
}

/* Overwrite `len` bytes at `off` in the log, to simulate damage. */
static void poke(off_t off, const void *bytes, size_t len)
{
    int fd = open(path, O_WRONLY);
    CHECK(fd >= 0);
    CHECK(pwrite(fd, bytes, len, off) == (ssize_t)len);
    close(fd);
}

/* Add raw bytes to the end of the log, to simulate a cut-off write. */
static void append_raw(const void *bytes, size_t len)
{
    int fd = open(path, O_WRONLY | O_APPEND);
    CHECK(fd >= 0);
    CHECK(write(fd, bytes, len) == (ssize_t)len);
    close(fd);
}

/* Collects every record applog_read_all() hands back. */
#define MAX_COLLECT 64
typedef struct {
    sample_t samples[MAX_COLLECT];
    int count;
    int stop_after;  /* return 1 after this many records; 0 means never */
} collector_t;

static int collect(const sample_t *sample, void *ctx)
{
    collector_t *c = ctx;
    if (c->count < MAX_COLLECT)
        c->samples[c->count] = *sample;
    c->count++;
    return (c->stop_after != 0 && c->count >= c->stop_after) ? 1 : 0;
}

/* Read the whole log; returns applog_read_all()'s result. */
static int read_back(collector_t *c)
{
    memset(c, 0, sizeof *c);
    return applog_read_all(path, collect, c);
}

/* Check that the log holds exactly seq 0..n-1, in order. */
static void check_records(int n)
{
    collector_t c;
    CHECK(read_back(&c) == 0);
    CHECK(c.count == n);
    for (int i = 0; i < n && i < c.count; i++) {
        sample_t want = make_sample((uint32_t)i);
        CHECK(same_sample(&c.samples[i], &want));
    }
}

/* Independent CRC-32 so the format test does not just trust applog.c. */
static uint32_t ref_crc32(const uint8_t *buf, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= buf[i];
        for (int bit = 0; bit < 8; bit++)
            crc = (crc & 1u) ? (crc >> 1) ^ 0xEDB88320u : crc >> 1;
    }
    return ~crc;
}

/* ---------------------------------------------------------------- tests */

static void test_open_new_log(void)
{
    use_log("new");
    applog_recovery_t rec = { 99, 99 };
    applog_t *log = applog_open(path, &rec);
    CHECK(log != NULL);
    CHECK(rec.records_ok == 0);
    CHECK(rec.bytes_truncated == 0);
    CHECK(file_size() == 0);
    CHECK(applog_close(log) == 0);
}

static void test_append_and_read_back(void)
{
    use_log("append");
    write_records(10);
    CHECK(file_size() == 10 * APPLOG_RECORD_SIZE);
    check_records(10);
}

static void test_record_layout(void)
{
    const uint8_t check_str[] = "123456789";
    CHECK(ref_crc32(check_str, 9) == 0xCBF43926u);  /* standard CRC-32 check value */

    use_log("layout");
    write_records(1);

    uint8_t rec[APPLOG_RECORD_SIZE];
    int fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    CHECK(read(fd, rec, sizeof rec) == (ssize_t)sizeof rec);
    close(fd);

    uint32_t magic, crc;
    sample_t s;
    memcpy(&magic, rec + 0, 4);
    memcpy(&s, rec + 4, sizeof s);
    memcpy(&crc, rec + 28, 4);

    sample_t want = make_sample(0);
    CHECK(magic == APPLOG_MAGIC);
    CHECK(same_sample(&s, &want));
    CHECK(crc == ref_crc32(rec, 28));
}

static void test_reserved_zeroed(void)
{
    use_log("reserved");
    applog_t *log = applog_open(path, NULL);
    CHECK(log != NULL);
    sample_t s = make_sample(0);
    memset(s.reserved, 0xAB, sizeof s.reserved);
    CHECK(applog_append(log, &s) == 0);
    CHECK(applog_close(log) == 0);

    collector_t c;
    CHECK(read_back(&c) == 0);
    CHECK(c.count == 1);
    for (size_t i = 0; i < sizeof c.samples[0].reserved; i++)
        CHECK(c.samples[0].reserved[i] == 0);
}

static void test_reopen_clean_log(void)
{
    use_log("reopen");
    write_records(5);

    applog_recovery_t rec;
    applog_t *log = applog_open(path, &rec);
    CHECK(log != NULL);
    CHECK(rec.records_ok == 5);
    CHECK(rec.bytes_truncated == 0);
    CHECK(applog_close(log) == 0);
    CHECK(file_size() == 5 * APPLOG_RECORD_SIZE);
}

static void test_recover_cut_off_write(void)
{
    use_log("cutoff");
    write_records(4);
    append_raw("partial-write", 13);  /* less than one record */

    applog_recovery_t rec;
    applog_t *log = applog_open(path, &rec);
    CHECK(log != NULL);
    CHECK(rec.records_ok == 4);
    CHECK(rec.bytes_truncated == 13);
    CHECK(applog_close(log) == 0);
    CHECK(file_size() == 4 * APPLOG_RECORD_SIZE);
    check_records(4);
}

static void test_recover_bad_checksum(void)
{
    use_log("badcrc");
    write_records(4);
    poke(3 * APPLOG_RECORD_SIZE + 12, "X", 1);  /* change a byte inside the last sample */

    applog_recovery_t rec;
    applog_t *log = applog_open(path, &rec);
    CHECK(log != NULL);
    CHECK(rec.records_ok == 3);
    CHECK(rec.bytes_truncated == APPLOG_RECORD_SIZE);
    CHECK(applog_close(log) == 0);
    check_records(3);
}

static void test_recover_bad_magic(void)
{
    use_log("badmagic");
    write_records(4);
    poke(3 * APPLOG_RECORD_SIZE, "ZZZZ", 4);

    applog_recovery_t rec;
    applog_t *log = applog_open(path, &rec);
    CHECK(log != NULL);
    CHECK(rec.records_ok == 3);
    CHECK(rec.bytes_truncated == APPLOG_RECORD_SIZE);
    CHECK(applog_close(log) == 0);
    check_records(3);
}

/* Chosen behavior: recovery stops at the first bad record, so damage in
 * the middle also drops the good records after it. */
static void test_recover_damage_in_middle(void)
{
    use_log("middle");
    write_records(6);
    poke(2 * APPLOG_RECORD_SIZE + 12, "X", 1);  /* damage record 2 of 0..5 */

    applog_recovery_t rec;
    applog_t *log = applog_open(path, &rec);
    CHECK(log != NULL);
    CHECK(rec.records_ok == 2);
    CHECK(rec.bytes_truncated == 4 * APPLOG_RECORD_SIZE);
    CHECK(applog_close(log) == 0);
    check_records(2);
}

static void test_append_after_recovery(void)
{
    use_log("after");
    write_records(3);
    append_raw("junk", 4);

    applog_t *log = applog_open(path, NULL);
    CHECK(log != NULL);
    for (uint32_t i = 3; i < 6; i++) {
        sample_t s = make_sample(i);
        CHECK(applog_append(log, &s) == 0);
    }
    CHECK(applog_close(log) == 0);

    CHECK(file_size() == 6 * APPLOG_RECORD_SIZE);
    check_records(6);
}

/* Simulate the disk filling up mid-write by capping the file size, so the
 * write stops partway through a record. */
static void test_partial_write_is_removed(void)
{
    use_log("partial");
    write_records(3);

    applog_t *log = applog_open(path, NULL);
    CHECK(log != NULL);

    struct rlimit old, cap;
    CHECK(getrlimit(RLIMIT_FSIZE, &old) == 0);
    cap = old;
    cap.rlim_cur = 3 * APPLOG_RECORD_SIZE + 10;  /* room for 10 more bytes only */
    signal(SIGXFSZ, SIG_IGN);  /* otherwise going over the cap kills the process */
    CHECK(setrlimit(RLIMIT_FSIZE, &cap) == 0);

    sample_t s = make_sample(3);
    errno = 0;
    CHECK(applog_append(log, &s) == -1);
    CHECK(errno == EFBIG);
    CHECK(file_size() == 3 * APPLOG_RECORD_SIZE);  /* the 10 partial bytes are gone */

    CHECK(setrlimit(RLIMIT_FSIZE, &old) == 0);
    signal(SIGXFSZ, SIG_DFL);

    /* With space available again, appends line up on record boundaries. */
    CHECK(applog_append(log, &s) == 0);
    CHECK(applog_close(log) == 0);
    check_records(4);
}

static void test_read_all_stops_early(void)
{
    use_log("stop");
    write_records(5);

    collector_t c;
    memset(&c, 0, sizeof c);
    c.stop_after = 2;
    CHECK(applog_read_all(path, collect, &c) == 1);
    CHECK(c.count == 2);
}

static void test_read_all_missing_file(void)
{
    use_log("missing");
    collector_t c;
    errno = 0;
    CHECK(read_back(&c) == -1);
    CHECK(errno == ENOENT);
    CHECK(c.count == 0);
}

static void test_read_all_leaves_damage_alone(void)
{
    use_log("readonly");
    write_records(3);
    append_raw("junk", 4);
    off_t before = file_size();

    check_records(3);
    CHECK(file_size() == before);  /* only applog_open() repairs the file */
}

static void test_small_cases(void)
{
    CHECK(applog_close(NULL) == 0);

    use_log("sync");
    applog_t *log = applog_open(path, NULL);
    CHECK(log != NULL);
    sample_t s = make_sample(0);
    CHECK(applog_append(log, &s) == 0);
    CHECK(applog_sync(log) == 0);
    CHECK(applog_close(log) == 0);

    char bad[300];
    snprintf(bad, sizeof bad, "%s/no-such-dir/x.log", tmpdir);
    errno = 0;
    CHECK(applog_open(bad, NULL) == NULL);
    CHECK(errno == ENOENT);
}

/* ------------------------------------------------------ retention tests */

#define DAY_MS  APPLOG_DAY_MS
#define BASE_MS 1700000000000LL  /* the first record's time in these tests */

static char tmp_path[300];  /* "<path>.tmp", the file applog_prune() uses */

/* Like use_log(), but also points tmp_path at "<path>.tmp" and removes it. */
static void use_prune_log(const char *name)
{
    use_log(name);
    snprintf(tmp_path, sizeof tmp_path, "%s.tmp", path);
    unlink(tmp_path);
}

static sample_t make_sample_at(uint32_t seq, int64_t ts)
{
    sample_t s = make_sample(seq);
    s.timestamp_ms = ts;
    return s;
}

/* Create a fresh log holding exactly these samples, in order. */
static void write_samples(const sample_t *s, int n)
{
    applog_t *log = applog_open(path, NULL);
    CHECK(log != NULL);
    for (int i = 0; i < n; i++)
        CHECK(applog_append(log, &s[i]) == 0);
    CHECK(applog_close(log) == 0);
}

/* Check that the log holds exactly these samples, in order, with every
 * field equal and the reserved bytes zero. */
static void check_samples(const sample_t *want, int n)
{
    collector_t c;
    CHECK(read_back(&c) == 0);
    CHECK(c.count == n);
    for (int i = 0; i < n && i < c.count; i++) {
        CHECK(same_sample(&c.samples[i], &want[i]));
        for (size_t j = 0; j < sizeof c.samples[i].reserved; j++)
            CHECK(c.samples[i].reserved[j] == 0);
    }
}

/* Read up to `max` bytes of the file at `p`; returns the count, -1 on error. */
static ssize_t slurp(const char *p, uint8_t *buf, size_t max)
{
    int fd = open(p, O_RDONLY);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, buf, max);
    close(fd);
    return n;
}

static int exists(const char *p)
{
    struct stat st;
    return lstat(p, &st) == 0;
}

static void test_prune_removes_old(void)
{
    use_prune_log("prune_old");
    sample_t s[10];
    for (int i = 0; i < 10; i++)
        s[i] = make_sample_at((uint32_t)i, BASE_MS + i * 4 * DAY_MS);  /* days 0..36 */
    write_samples(s, 10);

    /* "Now" is day 40, so the cutoff is day 10: records 0..2 are older. */
    int64_t cutoff = BASE_MS + 40 * DAY_MS - APPLOG_RETENTION_DAYS * DAY_MS;
    applog_t *log = applog_open(path, NULL);
    CHECK(log != NULL);
    applog_prune_t pr = { 99, 99 };
    CHECK(applog_prune(log, cutoff, &pr) == 0);
    CHECK(pr.records_kept == 7);
    CHECK(pr.records_removed == 3);
    CHECK(applog_close(log) == 0);

    CHECK(file_size() == 7 * APPLOG_RECORD_SIZE);
    check_samples(&s[3], 7);
    CHECK(!exists(tmp_path));

    /* The first record on disk is now s[3], with a valid magic and CRC. */
    uint8_t rec[APPLOG_RECORD_SIZE];
    CHECK(slurp(path, rec, sizeof rec) == (ssize_t)sizeof rec);
    uint32_t magic, crc;
    sample_t first;
    memcpy(&magic, rec + 0, 4);
    memcpy(&first, rec + 4, sizeof first);
    memcpy(&crc, rec + 28, 4);
    CHECK(magic == APPLOG_MAGIC);
    CHECK(same_sample(&first, &s[3]));
    CHECK(crc == ref_crc32(rec, 28));
}

static void test_prune_cutoff_boundary(void)
{
    use_prune_log("prune_edge");
    int64_t cutoff = BASE_MS + 31 * DAY_MS;
    sample_t s[3] = {
        make_sample_at(0, cutoff - 1),
        make_sample_at(1, cutoff),
        make_sample_at(2, cutoff + 1),
    };
    write_samples(s, 3);

    applog_t *log = applog_open(path, NULL);
    CHECK(log != NULL);
    applog_prune_t pr;
    CHECK(applog_prune(log, cutoff, &pr) == 0);
    CHECK(pr.records_kept == 2);
    CHECK(pr.records_removed == 1);
    CHECK(applog_close(log) == 0);
    check_samples(&s[1], 2);
}

static void test_prune_nothing_old(void)
{
    use_prune_log("prune_none");
    sample_t s[4];
    for (int i = 0; i < 4; i++)
        s[i] = make_sample_at((uint32_t)i, BASE_MS + i * DAY_MS);
    write_samples(s, 4);

    struct stat before, after;
    uint8_t bytes_before[256], bytes_after[256];
    CHECK(stat(path, &before) == 0);
    ssize_t n_before = slurp(path, bytes_before, sizeof bytes_before);

    applog_t *log = applog_open(path, NULL);
    CHECK(log != NULL);
    applog_prune_t pr = { 99, 99 };
    CHECK(applog_prune(log, BASE_MS, &pr) == 0);  /* every record is >= BASE_MS */
    CHECK(pr.records_kept == 4);
    CHECK(pr.records_removed == 0);
    CHECK(applog_close(log) == 0);

    CHECK(stat(path, &after) == 0);
    CHECK(before.st_ino == after.st_ino);  /* not rewritten */
    ssize_t n_after = slurp(path, bytes_after, sizeof bytes_after);
    CHECK(n_before == 4 * APPLOG_RECORD_SIZE);
    CHECK(n_after == n_before);
    CHECK(memcmp(bytes_before, bytes_after, (size_t)n_before) == 0);
    CHECK(!exists(tmp_path));
}

static void test_prune_everything_old(void)
{
    use_prune_log("prune_all");
    sample_t s[5];
    for (int i = 0; i < 5; i++)
        s[i] = make_sample_at((uint32_t)i, BASE_MS + i * DAY_MS);
    write_samples(s, 5);

    applog_t *log = applog_open(path, NULL);
    CHECK(log != NULL);
    applog_prune_t pr;
    CHECK(applog_prune(log, BASE_MS + 100 * DAY_MS, &pr) == 0);
    CHECK(pr.records_kept == 0);
    CHECK(pr.records_removed == 5);
    CHECK(file_size() == 0);

    sample_t fresh = make_sample_at(5, BASE_MS + 100 * DAY_MS);
    CHECK(applog_append(log, &fresh) == 0);
    CHECK(applog_close(log) == 0);

    applog_recovery_t rec;
    log = applog_open(path, &rec);
    CHECK(log != NULL);
    CHECK(rec.records_ok == 1);
    CHECK(rec.bytes_truncated == 0);
    CHECK(applog_close(log) == 0);
    check_samples(&fresh, 1);
}

static void test_append_after_prune(void)
{
    use_prune_log("prune_append");
    sample_t s[9];
    for (int i = 0; i < 6; i++)
        s[i] = make_sample_at((uint32_t)i, BASE_MS + i * DAY_MS);  /* days 0..5 */
    write_samples(s, 6);

    applog_t *log = applog_open(path, NULL);
    CHECK(log != NULL);
    applog_prune_t pr;
    CHECK(applog_prune(log, BASE_MS + 2 * DAY_MS, &pr) == 0);  /* drops days 0, 1 */
    CHECK(pr.records_removed == 2);
    for (int i = 6; i < 9; i++) {
        s[i] = make_sample_at((uint32_t)i, BASE_MS + i * DAY_MS);
        CHECK(applog_append(log, &s[i]) == 0);
    }
    CHECK(applog_close(log) == 0);

    applog_recovery_t rec;
    log = applog_open(path, &rec);
    CHECK(log != NULL);
    CHECK(rec.records_ok == 7);
    CHECK(rec.bytes_truncated == 0);
    CHECK(applog_close(log) == 0);
    check_samples(&s[2], 7);
}

/* The wall clock can step backwards (no RTC on the Pi), so each record is
 * judged on its own timestamp, not on its position in the file. */
static void test_prune_out_of_order(void)
{
    use_prune_log("prune_order");
    int64_t cutoff = BASE_MS + 30 * DAY_MS;
    sample_t s[6] = {
        make_sample_at(0, cutoff + 5 * DAY_MS),  /* keep */
        make_sample_at(1, cutoff - 2 * DAY_MS),  /* drop */
        make_sample_at(2, cutoff + 1 * DAY_MS),  /* keep */
        make_sample_at(3, cutoff - 9 * DAY_MS),  /* drop */
        make_sample_at(4, cutoff),               /* keep */
        make_sample_at(5, cutoff - 1),           /* drop */
    };
    write_samples(s, 6);

    applog_t *log = applog_open(path, NULL);
    CHECK(log != NULL);
    applog_prune_t pr;
    CHECK(applog_prune(log, cutoff, &pr) == 0);
    CHECK(pr.records_kept == 3);
    CHECK(pr.records_removed == 3);
    CHECK(applog_close(log) == 0);

    sample_t want[3] = { s[0], s[2], s[4] };
    check_samples(want, 3);
}

/* Simulated power loss before the rename: the log is complete and a
 * partial "<path>.tmp" is left behind. applog_open() deletes it. */
static void test_prune_leftover_tmp_removed(void)
{
    use_prune_log("prune_leftover");
    sample_t s[5];
    for (int i = 0; i < 5; i++)
        s[i] = make_sample_at((uint32_t)i, BASE_MS + i * DAY_MS);
    write_samples(s, 5);

    /* A cut-off copy: one full record, then garbage. */
    uint8_t partial[48];
    CHECK(slurp(path, partial, APPLOG_RECORD_SIZE) == APPLOG_RECORD_SIZE);
    memset(partial + APPLOG_RECORD_SIZE, 0x5A, sizeof partial - APPLOG_RECORD_SIZE);
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    CHECK(fd >= 0);
    CHECK(write(fd, partial, sizeof partial) == (ssize_t)sizeof partial);
    close(fd);

    applog_recovery_t rec;
    applog_t *log = applog_open(path, &rec);
    CHECK(log != NULL);
    CHECK(!exists(tmp_path));
    CHECK(rec.records_ok == 5);
    CHECK(rec.bytes_truncated == 0);
    check_samples(s, 5);

    /* Retention works normally afterwards. */
    applog_prune_t pr;
    CHECK(applog_prune(log, BASE_MS + 2 * DAY_MS, &pr) == 0);
    CHECK(pr.records_removed == 2);
    CHECK(applog_close(log) == 0);
    check_samples(&s[2], 3);
}

/* Simulated power loss after the rename, while the next record was being
 * appended: the pruned log ends in a cut-off record. Normal recovery
 * restores exactly the kept records. */
static void test_prune_crash_after_rename(void)
{
    use_prune_log("prune_crash");
    sample_t s[6];
    for (int i = 0; i < 6; i++)
        s[i] = make_sample_at((uint32_t)i, BASE_MS + i * DAY_MS);
    write_samples(s, 6);

    applog_t *log = applog_open(path, NULL);
    CHECK(log != NULL);
    applog_prune_t pr;
    CHECK(applog_prune(log, BASE_MS + 3 * DAY_MS, &pr) == 0);
    CHECK(pr.records_kept == 3);
    CHECK(applog_close(log) == 0);
    append_raw("partial-write", 13);

    applog_recovery_t rec;
    log = applog_open(path, &rec);
    CHECK(log != NULL);
    CHECK(rec.records_ok == 3);
    CHECK(rec.bytes_truncated == 13);
    CHECK(applog_close(log) == 0);
    check_samples(&s[3], 3);
}

/* Damage that appears after open: retention removes nothing and leaves the
 * file exactly as it was, for applog_open() to repair later. */
static void test_prune_damaged_log(void)
{
    use_prune_log("prune_damaged");
    sample_t s[6];
    for (int i = 0; i < 6; i++)
        s[i] = make_sample_at((uint32_t)i, BASE_MS + i * DAY_MS);
    write_samples(s, 6);

    applog_t *log = applog_open(path, NULL);
    CHECK(log != NULL);
    poke(4 * APPLOG_RECORD_SIZE + 12, "X", 1);

    uint8_t before[256], after[256];
    ssize_t n_before = slurp(path, before, sizeof before);

    applog_prune_t pr = { 99, 99 };
    errno = 0;
    CHECK(applog_prune(log, BASE_MS + 2 * DAY_MS, &pr) == -1);
    CHECK(errno == EIO);
    CHECK(pr.records_removed == 0);

    ssize_t n_after = slurp(path, after, sizeof after);
    CHECK(n_before == 6 * APPLOG_RECORD_SIZE);
    CHECK(n_after == n_before);
    CHECK(memcmp(before, after, (size_t)n_before) == 0);
    CHECK(!exists(tmp_path));
    CHECK(applog_close(log) == 0);
}

/* The disk fills up while the temp file is written (simulated with a
 * file-size cap). The original log is untouched and still usable. */
static void test_prune_disk_full(void)
{
    use_prune_log("prune_full");
    sample_t s[7];
    for (int i = 0; i < 6; i++)
        s[i] = make_sample_at((uint32_t)i, BASE_MS + i * DAY_MS);
    write_samples(s, 6);

    applog_t *log = applog_open(path, NULL);
    CHECK(log != NULL);
    uint8_t before[256], after[256];
    ssize_t n_before = slurp(path, before, sizeof before);

    struct rlimit old, cap;
    CHECK(getrlimit(RLIMIT_FSIZE, &old) == 0);
    cap = old;
    cap.rlim_cur = APPLOG_RECORD_SIZE + 8;  /* the temp file needs 3 records */
    signal(SIGXFSZ, SIG_IGN);
    CHECK(setrlimit(RLIMIT_FSIZE, &cap) == 0);

    applog_prune_t pr = { 99, 99 };
    errno = 0;
    CHECK(applog_prune(log, BASE_MS + 3 * DAY_MS, &pr) == -1);
    CHECK(errno == EFBIG);
    CHECK(pr.records_removed == 0);

    CHECK(setrlimit(RLIMIT_FSIZE, &old) == 0);
    signal(SIGXFSZ, SIG_DFL);

    ssize_t n_after = slurp(path, after, sizeof after);
    CHECK(n_after == n_before);
    CHECK(memcmp(before, after, (size_t)n_before) == 0);
    CHECK(!exists(tmp_path));

    s[6] = make_sample_at(6, BASE_MS + 6 * DAY_MS);
    CHECK(applog_append(log, &s[6]) == 0);
    CHECK(applog_close(log) == 0);
    check_samples(s, 7);
}

/* Something else already has the temp file's name: prune must not
 * overwrite or delete it, and must leave the log alone. */
static void test_prune_tmp_name_taken(void)
{
    use_prune_log("prune_taken");
    sample_t s[5];
    for (int i = 0; i < 4; i++)
        s[i] = make_sample_at((uint32_t)i, BASE_MS + i * DAY_MS);
    write_samples(s, 4);

    applog_t *log = applog_open(path, NULL);
    CHECK(log != NULL);

    static const char other[] = "someone else's file";
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    CHECK(fd >= 0);
    CHECK(write(fd, other, sizeof other) == (ssize_t)sizeof other);
    close(fd);

    uint8_t before[256], after[256];
    ssize_t n_before = slurp(path, before, sizeof before);

    applog_prune_t pr = { 99, 99 };
    errno = 0;
    CHECK(applog_prune(log, BASE_MS + 2 * DAY_MS, &pr) == -1);
    CHECK(errno == EEXIST);
    CHECK(pr.records_removed == 0);

    uint8_t tmp_bytes[64];
    CHECK(slurp(tmp_path, tmp_bytes, sizeof tmp_bytes) == (ssize_t)sizeof other);
    CHECK(memcmp(tmp_bytes, other, sizeof other) == 0);
    ssize_t n_after = slurp(path, after, sizeof after);
    CHECK(n_after == n_before);
    CHECK(memcmp(before, after, (size_t)n_before) == 0);

    s[4] = make_sample_at(4, BASE_MS + 4 * DAY_MS);
    CHECK(applog_append(log, &s[4]) == 0);
    CHECK(applog_close(log) == 0);
    check_samples(s, 5);
    unlink(tmp_path);
}

static void test_prune_result_and_handle(void)
{
    use_prune_log("prune_handle");
    sample_t s[8];
    for (int i = 0; i < 8; i++)
        s[i] = make_sample_at((uint32_t)i, BASE_MS + i * DAY_MS);
    write_samples(s, 8);

    applog_t *log = applog_open(path, NULL);
    CHECK(log != NULL);
    applog_prune_t pr;
    CHECK(applog_prune(log, BASE_MS + 5 * DAY_MS, &pr) == 0);
    CHECK(pr.records_kept == 3);
    CHECK(pr.records_removed == 5);
    CHECK(applog_prune(log, BASE_MS + 5 * DAY_MS, NULL) == 0);  /* NULL result, nothing left to remove */
    CHECK(applog_sync(log) == 0);
    CHECK(applog_close(log) == 0);

    applog_recovery_t rec;
    log = applog_open(path, &rec);
    CHECK(log != NULL);
    CHECK(rec.records_ok == pr.records_kept);
    CHECK(rec.bytes_truncated == 0);
    CHECK(applog_close(log) == 0);
    check_samples(&s[5], 3);
}

/* ----------------------------------------------------------------- main */

#define RUN(test)                                    \
    do {                                             \
        int before = failures;                       \
        test();                                      \
        printf("%s %s\n", failures == before ? "PASS" : "FAIL", #test); \
    } while (0)

int main(void)
{
    if (mkdtemp(tmpdir) == NULL) {
        perror("mkdtemp");
        return 1;
    }

    RUN(test_open_new_log);
    RUN(test_append_and_read_back);
    RUN(test_record_layout);
    RUN(test_reserved_zeroed);
    RUN(test_reopen_clean_log);
    RUN(test_recover_cut_off_write);
    RUN(test_recover_bad_checksum);
    RUN(test_recover_bad_magic);
    RUN(test_recover_damage_in_middle);
    RUN(test_append_after_recovery);
    RUN(test_partial_write_is_removed);
    RUN(test_read_all_stops_early);
    RUN(test_read_all_missing_file);
    RUN(test_read_all_leaves_damage_alone);
    RUN(test_small_cases);
    RUN(test_prune_removes_old);
    RUN(test_prune_cutoff_boundary);
    RUN(test_prune_nothing_old);
    RUN(test_prune_everything_old);
    RUN(test_append_after_prune);
    RUN(test_prune_out_of_order);
    RUN(test_prune_leftover_tmp_removed);
    RUN(test_prune_crash_after_rename);
    RUN(test_prune_damaged_log);
    RUN(test_prune_disk_full);
    RUN(test_prune_tmp_name_taken);
    RUN(test_prune_result_and_handle);

    /* Clean up every log file the tests created, then the directory. */
    static const char *names[] = {
        "new", "append", "layout", "reserved", "reopen", "cutoff", "badcrc",
        "badmagic", "middle", "after", "partial", "stop", "readonly", "sync",
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        use_log(names[i]);
    }
    static const char *prune_names[] = {
        "prune_old", "prune_edge", "prune_none", "prune_all", "prune_append",
        "prune_order", "prune_leftover", "prune_crash", "prune_damaged",
        "prune_full", "prune_taken", "prune_handle",
    };
    for (size_t i = 0; i < sizeof prune_names / sizeof prune_names[0]; i++) {
        use_prune_log(prune_names[i]);  /* removes the log and its .tmp */
    }
    rmdir(tmpdir);

    printf("\n%d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
