/* Needed for clock_gettime and the POSIX socket calls under -std=c17. */
#define _XOPEN_SOURCE 700

#include "ipc.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define SUN_PATH_SIZE (sizeof(((struct sockaddr_un *)0)->sun_path))

bool ipc_path_fits(const char *path)
{
    return path != NULL && path[0] != '\0' && strlen(path) < SUN_PATH_SIZE;
}

/* Close `fd` without losing the errno that explains the failure; returns -1. */
static int fail_and_close(int fd)
{
    int saved = errno;
    close(fd);
    errno = saved;
    return -1;
}

int ipc_connect(const char *path)
{
    if (path == NULL || path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    size_t len = strlen(path);
    if (len >= SUN_PATH_SIZE) {
        errno = ENAMETOOLONG;
        return -1;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
        return fail_and_close(fd);
    }

#ifdef SO_NOSIGPIPE
    /* macOS has no MSG_NOSIGNAL; this stops SIGPIPE on the socket instead. */
    int one = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one) != 0) {
        return fail_and_close(fd);
    }
#endif

    struct timeval timeout;
    timeout.tv_sec = IPC_SEND_TIMEOUT_MS / 1000;
    timeout.tv_usec = (IPC_SEND_TIMEOUT_MS % 1000) * 1000;
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout) != 0) {
        return fail_and_close(fd);
    }

    /* Connect without blocking: a hub that has stopped accepting would
     * otherwise leave connect() waiting on its full backlog. */
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0) {
        return fail_and_close(fd);
    }
    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        return fail_and_close(fd);
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, len);
    if (connect(fd, (const struct sockaddr *)&addr, sizeof addr) != 0) {
        if (errno == EINPROGRESS) {
            errno = EAGAIN;  /* same meaning: the hub is not taking connections */
        }
        return fail_and_close(fd);
    }

    if (fcntl(fd, F_SETFL, flags) != 0) {
        return fail_and_close(fd);
    }
    return fd;
}

/* Monotonic clock in milliseconds. Returns 0, or -1 on error. */
static int mono_ms(int64_t *out)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return -1;
    }
    *out = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    return 0;
}

int ipc_send_sample(int fd, const sample_t *s)
{
    if (fd < 0 || s == NULL) {
        errno = EINVAL;
        return -1;
    }

    int send_flags = 0;
#ifdef MSG_NOSIGNAL
    send_flags = MSG_NOSIGNAL;
#endif

    int64_t deadline;
    if (mono_ms(&deadline) != 0) {
        return -1;
    }
    deadline += IPC_SEND_TIMEOUT_MS;

    const uint8_t *p = (const uint8_t *)s;
    size_t left = sizeof *s;
    while (left > 0) {
        ssize_t n = send(fd, p, left, send_flags);
        if (n > 0) {
            p += (size_t)n;
            left -= (size_t)n;
        } else if (n < 0 && errno != EINTR) {
            return -1;  /* includes EAGAIN when SO_SNDTIMEO expires */
        }

        /* The socket timeout is per call; this bounds the whole message. */
        if (left > 0) {
            int64_t now;
            if (mono_ms(&now) != 0) {
                return -1;
            }
            if (now >= deadline) {
                errno = ETIMEDOUT;
                return -1;
            }
        }
    }
    return 0;
}

void ipc_rx_init(ipc_rx_t *rx)
{
    if (rx != NULL) {
        memset(rx, 0, sizeof *rx);
    }
}

int ipc_rx_feed(ipc_rx_t *rx, const void *data, size_t len,
                ipc_rx_fn fn, void *ctx)
{
    if (rx == NULL || fn == NULL || (data == NULL && len > 0)) {
        return -1;
    }

    const uint8_t *p = (const uint8_t *)data;
    int delivered = 0;
    while (len > 0) {
        size_t room = sizeof rx->buf - rx->have;
        size_t take = room;
        if (len < room) {
            take = len;
        }
        memcpy(rx->buf + rx->have, p, take);
        rx->have += take;
        p += take;
        len -= take;

        if (rx->have == sizeof rx->buf) {
            /* Copy out so the sample is properly aligned for the callback. */
            sample_t s;
            memcpy(&s, rx->buf, sizeof s);
            rx->have = 0;
            delivered++;
            if (fn(&s, ctx) != 0) {
                return delivered;
            }
        }
    }
    return delivered;
}

size_t ipc_rx_pending(const ipc_rx_t *rx)
{
    if (rx == NULL) {
        return 0;
    }
    return rx->have;
}

void ipc_client_init(ipc_client_t *c, const char *path)
{
    c->path = path;
    c->fd = -1;
    c->was_down = false;
    c->last_errno = 0;
}

ipc_result_t ipc_client_send(ipc_client_t *c, const sample_t *samples, size_t n)
{
    bool ok = true;

    if (c->fd < 0) {
        c->fd = ipc_connect(c->path);
        if (c->fd < 0) {
            c->last_errno = errno;
            ok = false;
        }
    }
    for (size_t i = 0; ok && i < n; i++) {
        if (ipc_send_sample(c->fd, &samples[i]) != 0) {
            c->last_errno = errno;
            ok = false;
            ipc_client_close(c);  /* a partial message may be on the wire */
        }
    }

    if (ok) {
        if (c->was_down) {
            c->was_down = false;
            return IPC_RECOVERED;
        }
        return IPC_OK;
    }
    if (!c->was_down) {
        c->was_down = true;
        return IPC_DOWN_NEW;
    }
    return IPC_DOWN;
}

void ipc_client_close(ipc_client_t *c)
{
    if (c->fd >= 0) {
        /* Nothing useful to do if closing a socket fails. */
        close(c->fd);
        c->fd = -1;
    }
}
