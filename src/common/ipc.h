#ifndef IPC_H
#define IPC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sample.h"

/*
 * Sensor-to-hub messaging (Mechanism E). Each sensor process connects to
 * the hub over a Unix domain stream socket (AF_UNIX, SOCK_STREAM; macOS
 * has no SOCK_SEQPACKET for Unix sockets) and sends its readings. A message
 * is exactly one sample_t, sent as raw bytes in native byte order, so
 * sender and hub must be on the same machine, like the storage log.
 *
 * A stream has no message boundaries, so the hub reassembles messages with
 * the ipc_rx_* functions below. There is no framing or resync: if a send
 * fails, a partial message may already be on the wire, so the sender must
 * close the connection. The hub drops the incomplete bytes of a connection
 * when it closes, so the stream never gets out of step.
 *
 * Functions return 0 on success and -1 on failure with errno set, unless
 * noted otherwise.
 */

/* The longest a send may block on a hub that is not reading, in ms. */
#define IPC_SEND_TIMEOUT_MS 1000

/*
 * True if `path` can be used as a socket path: not NULL, not empty, and
 * short enough to fit in sockaddr_un.sun_path (104 bytes on macOS, 108 on
 * Linux, including the NUL).
 */
bool ipc_path_fits(const char *path);

/*
 * Connect to the hub's socket at `path`. Returns the connected fd, or -1
 * with errno set: EINVAL for a NULL or empty path, ENAMETOOLONG if the
 * path does not fit, ENOENT or ECONNREFUSED if no hub is listening, and
 * EAGAIN if the hub is not accepting connections. The connect itself never
 * blocks. The fd is close-on-exec, sends on it time out after
 * IPC_SEND_TIMEOUT_MS, and SIGPIPE will not be raised when the hub is gone.
 */
int ipc_connect(const char *path);

/*
 * Send one sample on an fd from ipc_connect(), retrying on EINTR and on a
 * partial write. Gives up and returns -1 once about IPC_SEND_TIMEOUT_MS has
 * passed for the whole message (errno EAGAIN or ETIMEDOUT), or on any other
 * error (EPIPE or ECONNRESET if the hub closed). After a failure the
 * connection must be closed; see above.
 */
int ipc_send_sample(int fd, const sample_t *s);

/* ---- Receiving (for the hub) ---- */

/* Reassembly state for one connection. Make one per connection and set it
 * up with ipc_rx_init(); the fields are private. */
typedef struct {
    uint8_t buf[sizeof(sample_t)];
    size_t  have;  /* bytes of the current message received so far */
} ipc_rx_t;

/* Called once per complete sample. Return 0 to continue or nonzero to stop. */
typedef int (*ipc_rx_fn)(const sample_t *s, void *ctx);

void ipc_rx_init(ipc_rx_t *rx);

/*
 * Feed `len` bytes just read from the connection. Bytes are collected until
 * a whole sample_t has arrived, then `fn` is called with it, so a chunk may
 * hold several messages or part of one, and a message may be split across
 * chunks, down to one byte at a time. Returns the number of samples passed
 * to `fn`, or -1 if `rx` or `fn` is NULL, or `data` is NULL with `len` above
 * 0. If `fn` returns nonzero, feeding stops after that sample and any
 * remaining bytes in this chunk are dropped.
 */
int ipc_rx_feed(ipc_rx_t *rx, const void *data, size_t len,
                ipc_rx_fn fn, void *ctx);

/* Bytes of an incomplete message held so far (0 if none). */
size_t ipc_rx_pending(const ipc_rx_t *rx);

/* ---- Reconnecting sender (for the sensor processes) ---- */

/* What ipc_client_send() did, so the caller can log changes once. */
typedef enum {
    IPC_OK,         /* sent */
    IPC_RECOVERED,  /* sent, and the previous attempt had failed: log "reconnected" */
    IPC_DOWN_NEW,   /* dropped, and this is the first failure: log "unavailable" */
    IPC_DOWN        /* dropped, and the hub was already down: stay quiet */
} ipc_result_t;

typedef struct {
    const char *path;       /* hub socket path (not copied) */
    int         fd;         /* connected fd, or -1 */
    bool        was_down;   /* the last attempt failed */
    int         last_errno; /* errno of the last failure, for the log line */
} ipc_client_t;

void ipc_client_init(ipc_client_t *c, const char *path);

/*
 * Send `n` samples in order. If there is no connection, one connect attempt
 * is made (one per call, not per sample). On any failure the connection is
 * closed, the samples not yet sent are dropped, and the next call tries to
 * connect again. Nothing is printed here; the caller logs from the result.
 */
ipc_result_t ipc_client_send(ipc_client_t *c, const sample_t *samples, size_t n);

/* Close the connection if there is one. Safe to call at any time. */
void ipc_client_close(ipc_client_t *c);

#endif /* IPC_H */
