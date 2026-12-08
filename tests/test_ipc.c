/* Needed for mkdtemp, setenv, and the socket calls under -std=c17. */
#define _XOPEN_SOURCE 700

#include "../src/common/ipc.h"
#include "../src/common/logtime.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/*
 * Tests for the sensor-to-hub messaging (Mechanism E) and the log
 * timestamp. Each test uses its own socket inside a fresh temporary
 * directory, with a small listener standing in for the hub. The tests run
 * in one thread: they send a modest batch, then drain the receiving end, so
 * a full socket buffer cannot deadlock them. CHECK() reports a failure and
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

static char tmpdir[] = "/tmp/test_ipc.XXXXXX";  /* short: sun_path is only 104 on macOS */
static char sock_path[256];

/* Point `sock_path` at a socket for one test, removing any leftover. */
static void use_sock(const char *name)
{
    snprintf(sock_path, sizeof sock_path, "%s/%s.sock", tmpdir, name);
    unlink(sock_path);
}

/* A listening socket at `sock_path`, standing in for the hub. */
static int listen_on(const char *path)
{
    int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(lfd >= 0);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, strlen(path));
    unlink(path);
    CHECK(bind(lfd, (const struct sockaddr *)&addr, sizeof addr) == 0);
    CHECK(listen(lfd, 8) == 0);
    return lfd;
}

/* Accept a connection that ipc_connect() already completed. */
static int accept_conn(int lfd)
{
    int afd = accept(lfd, NULL, NULL);
    CHECK(afd >= 0);
    return afd;
}

static void set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    CHECK(flags >= 0);
    CHECK(fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0);
}

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* A sample that differs from every other `i`, in every field. */
static sample_t make_sample(uint32_t i)
{
    sample_t s;
    memset(&s, 0, sizeof s);
    s.timestamp_ms = 1700000000000LL + (int64_t)i * 30000;
    s.seq = i;
    s.value = (float)i * 0.25f - 100.0f;
    s.sensor = (uint8_t)(1 + i % 3);
    s.status = (uint8_t)(i % 3);
    return s;
}

#define MAX_GOT 1200

typedef struct {
    sample_t got[MAX_GOT];
    size_t   count;       /* samples seen, even past MAX_GOT */
    size_t   stop_after;  /* if nonzero, ask the feeder to stop at this count */
} collector_t;

static collector_t coll;

static int collect(const sample_t *s, void *ctx)
{
    collector_t *c = ctx;
    if (c->count < MAX_GOT) {
        c->got[c->count] = *s;
    }
    c->count++;
    if (c->stop_after != 0 && c->count >= c->stop_after) {
        return 1;
    }
    return 0;
}

/* Read everything waiting on the non-blocking `fd` into `rx`. */
static void drain(int fd, ipc_rx_t *rx)
{
    uint8_t buf[512];
    while (true) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n <= 0) {
            break;
        }
        CHECK(ipc_rx_feed(rx, buf, (size_t)n, collect, &coll) >= 0);
    }
}

static void test_roundtrip(void)
{
    use_sock("roundtrip");
    int lfd = listen_on(sock_path);
    int cfd = ipc_connect(sock_path);
    CHECK(cfd >= 0);
    int afd = accept_conn(lfd);
    set_nonblocking(afd);

    memset(&coll, 0, sizeof coll);
    ipc_rx_t rx;
    ipc_rx_init(&rx);

    /* 1000 samples in batches of 50 (1200 bytes), draining after each. */
    for (uint32_t batch = 0; batch < 20; batch++) {
        for (uint32_t k = 0; k < 50; k++) {
            sample_t s = make_sample(batch * 50 + k);
            CHECK(ipc_send_sample(cfd, &s) == 0);
        }
        drain(afd, &rx);
    }

    CHECK(coll.count == 1000);
    size_t bad = 0;
    for (uint32_t i = 0; i < 1000 && i < MAX_GOT; i++) {
        sample_t expected = make_sample(i);
        if (memcmp(&coll.got[i], &expected, sizeof expected) != 0) {
            bad++;
        }
    }
    CHECK(bad == 0);  /* byte for byte, in order */
    CHECK(ipc_rx_pending(&rx) == 0);

    close(cfd);
    close(afd);
    close(lfd);
}

/* Five samples laid end to end, as they would arrive on a stream. */
#define STREAM_SAMPLES 5
#define STREAM_BYTES   (STREAM_SAMPLES * sizeof(sample_t))

static void make_stream(uint8_t *stream)
{
    for (uint32_t i = 0; i < STREAM_SAMPLES; i++) {
        sample_t s = make_sample(i);
        memcpy(stream + i * sizeof s, &s, sizeof s);
    }
}

static size_t count_mismatches(size_t n)
{
    size_t bad = 0;
    for (uint32_t i = 0; i < n; i++) {
        sample_t expected = make_sample(i);
        if (memcmp(&coll.got[i], &expected, sizeof expected) != 0) {
            bad++;
        }
    }
    return bad;
}

static void test_rx_partial(void)
{
    uint8_t stream[STREAM_BYTES];
    make_stream(stream);

    /* One byte at a time: a sample appears exactly when its last byte does. */
    memset(&coll, 0, sizeof coll);
    ipc_rx_t rx;
    ipc_rx_init(&rx);
    size_t wrong_count = 0;
    size_t wrong_pending = 0;
    for (size_t i = 0; i < STREAM_BYTES; i++) {
        CHECK(ipc_rx_feed(&rx, &stream[i], 1, collect, &coll) >= 0);
        if (coll.count != (i + 1) / sizeof(sample_t)) {
            wrong_count++;
        }
        if (ipc_rx_pending(&rx) != (i + 1) % sizeof(sample_t)) {
            wrong_pending++;
        }
    }
    CHECK(wrong_count == 0);
    CHECK(wrong_pending == 0);
    CHECK(coll.count == STREAM_SAMPLES);
    CHECK(count_mismatches(STREAM_SAMPLES) == 0);

    /* Uneven chunks, some ending mid-message (7 + 31 + 1 + 50 + 31 = 120). */
    memset(&coll, 0, sizeof coll);
    ipc_rx_init(&rx);
    static const size_t chunks[] = { 7, 31, 1, 50, 31 };
    size_t used = 0;
    size_t wrong = 0;
    for (size_t k = 0; k < sizeof chunks / sizeof chunks[0]; k++) {
        CHECK(ipc_rx_feed(&rx, stream + used, chunks[k], collect, &coll) >= 0);
        used += chunks[k];
        if (coll.count != used / sizeof(sample_t)) {
            wrong++;
        }
    }
    CHECK(used == STREAM_BYTES);
    CHECK(wrong == 0);
    CHECK(coll.count == STREAM_SAMPLES);
    CHECK(count_mismatches(STREAM_SAMPLES) == 0);

    /* A chunk holding two and a half messages, then the rest. */
    memset(&coll, 0, sizeof coll);
    ipc_rx_init(&rx);
    CHECK(ipc_rx_feed(&rx, stream, 60, collect, &coll) == 2);
    CHECK(ipc_rx_pending(&rx) == 12);
    CHECK(ipc_rx_feed(&rx, stream + 60, STREAM_BYTES - 60, collect, &coll) == 3);
    CHECK(ipc_rx_pending(&rx) == 0);
    CHECK(coll.count == STREAM_SAMPLES);
    CHECK(count_mismatches(STREAM_SAMPLES) == 0);
}

static void test_rx_edges(void)
{
    uint8_t stream[STREAM_BYTES];
    make_stream(stream);
    ipc_rx_t rx;
    ipc_rx_init(&rx);
    memset(&coll, 0, sizeof coll);

    CHECK(ipc_rx_feed(&rx, stream, 0, collect, &coll) == 0);
    CHECK(ipc_rx_feed(&rx, NULL, 0, collect, &coll) == 0);
    CHECK(ipc_rx_feed(&rx, NULL, 5, collect, &coll) == -1);
    CHECK(ipc_rx_feed(NULL, stream, 5, collect, &coll) == -1);
    CHECK(ipc_rx_feed(&rx, stream, 5, NULL, &coll) == -1);
    CHECK(ipc_rx_pending(&rx) == 0);
    CHECK(ipc_rx_pending(NULL) == 0);

    /* The callback can stop the feed; the rest of that chunk is dropped. */
    coll.stop_after = 1;
    CHECK(ipc_rx_feed(&rx, stream, 2 * sizeof(sample_t), collect, &coll) == 1);
    CHECK(coll.count == 1);
    CHECK(ipc_rx_pending(&rx) == 0);
}

static void test_connect_missing(void)
{
    use_sock("missing");
    errno = 0;
    CHECK(ipc_connect(sock_path) == -1);
    CHECK(errno == ENOENT);

    /* A socket file nobody is listening on any more. */
    use_sock("stale");
    int lfd = listen_on(sock_path);
    close(lfd);  /* the file stays behind */
    errno = 0;
    CHECK(ipc_connect(sock_path) == -1);
    CHECK(errno == ECONNREFUSED);

    /* Failing 1000 times must not leak fds, or we would hit EMFILE. */
    use_sock("never");
    size_t wrong = 0;
    for (int i = 0; i < 1000; i++) {
        errno = 0;
        if (ipc_connect(sock_path) != -1 || errno != ENOENT) {
            wrong++;
        }
    }
    CHECK(wrong == 0);
}

static void test_send_after_peer_close(void)
{
    /* The default action for SIGPIPE ends the process, so surviving this
     * test shows the send did not raise it. */
    CHECK(signal(SIGPIPE, SIG_DFL) != SIG_ERR);

    use_sock("closed");
    int lfd = listen_on(sock_path);
    int cfd = ipc_connect(sock_path);
    CHECK(cfd >= 0);
    int afd = accept_conn(lfd);
    close(afd);  /* the hub goes away */

    sample_t s = make_sample(1);
    bool failed = false;
    int err = 0;
    for (int i = 0; i < 20 && !failed; i++) {
        errno = 0;
        if (ipc_send_sample(cfd, &s) == -1) {
            failed = true;
            err = errno;
        }
    }
    CHECK(failed);
    CHECK(err == EPIPE || err == ECONNRESET);

    /* And it keeps failing cleanly. */
    CHECK(ipc_send_sample(cfd, &s) == -1);

    close(cfd);
    close(lfd);
}

static void test_path_too_long(void)
{
    size_t limit = sizeof(((struct sockaddr_un *)0)->sun_path);
    char path[512];

    /* `limit` characters leave no room for the NUL. */
    memset(path, 'a', limit);
    path[limit] = '\0';
    CHECK(!ipc_path_fits(path));
    errno = 0;
    CHECK(ipc_connect(path) == -1);
    CHECK(errno == ENAMETOOLONG);

    /* One shorter fits, so it gets as far as failing to find the socket. */
    path[limit - 1] = '\0';
    CHECK(ipc_path_fits(path));
    errno = 0;
    CHECK(ipc_connect(path) == -1);
    CHECK(errno == ENOENT);

    CHECK(!ipc_path_fits(NULL));
    CHECK(!ipc_path_fits(""));
    errno = 0;
    CHECK(ipc_connect(NULL) == -1);
    CHECK(errno == EINVAL);
    errno = 0;
    CHECK(ipc_connect("") == -1);
    CHECK(errno == EINVAL);
}

static void test_send_bad_args(void)
{
    sample_t s = make_sample(1);
    CHECK(ipc_send_sample(-1, &s) == -1);

    use_sock("badargs");
    int lfd = listen_on(sock_path);
    int cfd = ipc_connect(sock_path);
    CHECK(cfd >= 0);
    CHECK(ipc_send_sample(cfd, NULL) == -1);
    close(cfd);
    CHECK(ipc_send_sample(cfd, &s) == -1);  /* closed fd */
    close(lfd);
}

static void test_stuck_peer(void)
{
    use_sock("stuck");
    int lfd = listen_on(sock_path);
    int cfd = ipc_connect(sock_path);
    CHECK(cfd >= 0);
    int afd = accept_conn(lfd);  /* accepted, but never read from */

    /* Keep sending until the socket buffer is full; that send must give
     * up after about a second instead of waiting for a reader. */
    sample_t s = make_sample(1);
    bool failed = false;
    int64_t elapsed = 0;
    int err = 0;
    for (int i = 0; i < 100000 && !failed; i++) {
        int64_t start = now_ms();
        errno = 0;
        if (ipc_send_sample(cfd, &s) == -1) {
            failed = true;
            err = errno;
            elapsed = now_ms() - start;
        }
    }
    CHECK(failed);
    CHECK(elapsed < 3000);
    CHECK(err == EAGAIN || err == EWOULDBLOCK || err == ETIMEDOUT);

    close(cfd);
    close(afd);
    close(lfd);
}

static void test_client_reconnect(void)
{
    use_sock("client");  /* no listener yet */
    ipc_client_t c;
    ipc_client_init(&c, sock_path);
    sample_t s = make_sample(1);

    CHECK(ipc_client_send(&c, &s, 1) == IPC_DOWN_NEW);  /* first failure */
    CHECK(c.last_errno == ENOENT);
    CHECK(ipc_client_send(&c, &s, 1) == IPC_DOWN);      /* quiet after that */

    /* The hub comes up: the next send reconnects and arrives. */
    int lfd = listen_on(sock_path);
    CHECK(ipc_client_send(&c, &s, 1) == IPC_RECOVERED);
    int afd = accept_conn(lfd);
    set_nonblocking(afd);
    memset(&coll, 0, sizeof coll);
    ipc_rx_t rx;
    ipc_rx_init(&rx);
    drain(afd, &rx);
    CHECK(coll.count == 1);
    CHECK(count_mismatches(0) == 0);
    sample_t expected = make_sample(1);
    CHECK(memcmp(&coll.got[0], &expected, sizeof expected) == 0);

    /* Healthy again: sends are plain OK, and a pair arrives in order. */
    sample_t pair[2] = { make_sample(2), make_sample(3) };
    CHECK(ipc_client_send(&c, pair, 2) == IPC_OK);
    drain(afd, &rx);
    CHECK(coll.count == 3);
    sample_t e2 = make_sample(2);
    sample_t e3 = make_sample(3);
    CHECK(memcmp(&coll.got[1], &e2, sizeof e2) == 0);
    CHECK(memcmp(&coll.got[2], &e3, sizeof e3) == 0);

    /* The hub drops the connection: the first failed send is DOWN_NEW. */
    close(afd);
    ipc_result_t r = IPC_OK;
    for (int i = 0; i < 20 && r == IPC_OK; i++) {
        r = ipc_client_send(&c, &s, 1);
    }
    CHECK(r == IPC_DOWN_NEW);
    CHECK(c.fd == -1);

    /* The listener is still there, so the next send reconnects. */
    CHECK(ipc_client_send(&c, &s, 1) == IPC_RECOVERED);
    int afd2 = accept_conn(lfd);
    set_nonblocking(afd2);
    memset(&coll, 0, sizeof coll);
    ipc_rx_init(&rx);
    drain(afd2, &rx);
    CHECK(coll.count == 1);

    ipc_client_close(&c);
    ipc_client_close(&c);  /* closing twice is fine */
    close(afd2);
    close(lfd);
}

static void test_log_timestamp(void)
{
    /* 2026-12-08 01:54:40 UTC, in zones with fixed offsets. */
    const time_t t = 1796694880;
    char buf[LOG_TIMESTAMP_SIZE];

    CHECK(setenv("TZ", "MST7", 1) == 0);
    tzset();
    CHECK(log_timestamp(t, buf, sizeof buf) == 0);
    CHECK(strcmp(buf, "2026-12-07T18:54:40-07:00") == 0);

    CHECK(setenv("TZ", "UTC0", 1) == 0);
    tzset();
    CHECK(log_timestamp(t, buf, sizeof buf) == 0);
    CHECK(strcmp(buf, "2026-12-08T01:54:40+00:00") == 0);

    CHECK(setenv("TZ", "IST-5:30", 1) == 0);  /* a half-hour offset */
    tzset();
    CHECK(log_timestamp(t, buf, sizeof buf) == 0);
    CHECK(strcmp(buf, "2026-12-08T07:24:40+05:30") == 0);

    char small[10];
    CHECK(log_timestamp(t, small, sizeof small) == -1);  /* does not fit */
    CHECK(log_timestamp(t, NULL, 32) == -1);

    unsetenv("TZ");
    tzset();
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
    if (mkdtemp(tmpdir) == NULL) {
        perror("mkdtemp");
        return 1;
    }
    /* A hang (for example a send that never times out) ends the run. */
    alarm(60);

    RUN(test_roundtrip);
    RUN(test_rx_partial);
    RUN(test_rx_edges);
    RUN(test_connect_missing);
    RUN(test_send_after_peer_close);
    RUN(test_path_too_long);
    RUN(test_send_bad_args);
    RUN(test_stuck_peer);
    RUN(test_client_reconnect);
    RUN(test_log_timestamp);

    /* Remove the socket files, then the directory. */
    DIR *dir = opendir(tmpdir);
    if (dir != NULL) {
        struct dirent *e;
        while ((e = readdir(dir)) != NULL) {
            if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) {
                char path[512];
                snprintf(path, sizeof path, "%s/%s", tmpdir, e->d_name);
                unlink(path);
            }
        }
        closedir(dir);
    }
    rmdir(tmpdir);

    printf("\n%d checks, %d failed\n", checks, failures);
    if (failures == 0) {
        return 0;
    }
    return 1;
}
