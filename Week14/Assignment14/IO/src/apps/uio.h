/*
 * uio.h: a small asynchronous I/O engine (Level 1). This header is the specification.
 *
 * The caller queues reads and writes (no system call), submits them as one batch, and
 * later collects the completions, in any order. Every request carries a tag chosen by
 * the caller, and its completion returns the same tag.
 *
 *   struct uio *u = uio_open(&(struct uio_opt){ .depth = 16 });
 *   uio_read(u, fd, buf, 4096, off, 7);     queue, tag 7
 *   uio_submit(u);                          one batch
 *   n = uio_wait(u, cqe, 1, 16);            at least 1 completion, at most 16
 *   cqe[0].tag == 7, cqe[0].res == 4096
 *
 * Backends: io_uring (liburing), or a thread pool when io_uring cannot be used
 * (io_uring_queue_init fails with -ENOSYS or -EPERM, or UIO_THREADS is set).
 * Both backends must give the same results.
 */
#ifndef UIO_H
#define UIO_H
#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>

struct uio;

struct uio_opt {
    unsigned depth;  /* requests in flight at most (queued + submitted, not yet returned), 1..256 */
    unsigned nbufs;  /* buffers allocated by uio_open, 4096-aligned (for O_DIRECT); 0 = none */
    size_t buf_size; /* bytes per buffer */
    int flags;
};
/* Buffer registration and SQ polling apply to the io_uring backend. */
#define UIO_FIXED_BUFS 1 /* register the engine's buffers and use fixed operations */
#define UIO_SQPOLL     2 /* ask for SQ polling, retry without it if refused */
#define UIO_THREADS    4 /* force the thread pool */

enum uio_mode { UIO_MODE_URING = 1, UIO_MODE_THREADS = 2 };

struct uio_cqe {
    uint64_t tag;
    int64_t res; /* bytes transferred, or -errno */
};

struct uio *uio_open(const struct uio_opt *o); /* NULL on error, errno set */
int uio_mode(const struct uio *u);             /* enum uio_mode */
void *uio_buf(struct uio *u, unsigned i);      /* buffer i, NULL if i >= nbufs */

/* Queue one request. No system call. Returns 0, or -EBUSY when depth requests are in flight.
 * off = -1 means the current file position (pipes and sockets). */
int uio_read(struct uio *u, int fd, void *buf, size_t len, off_t off, uint64_t tag);
int uio_write(struct uio *u, int fd, const void *buf, size_t len, off_t off, uint64_t tag);
/* Write, then fdatasync(fd) after the write has completed. One completion for both. */
int uio_write_sync(struct uio *u, int fd, const void *buf, size_t len, off_t off, uint64_t tag);

/* Submit everything queued. Returns the number of requests submitted, or -errno. */
int uio_submit(struct uio *u);

/* Wait until at least min completions are available (min <= uio_inflight), then return up
 * to max of them in out[]. min = 0 never blocks. Returns the number returned, or -errno.
 * Requests queued but not submitted are submitted first. */
int uio_wait(struct uio *u, struct uio_cqe *out, int min, int max);

int uio_inflight(const struct uio *u);
void uio_close(struct uio *u); /* waits for everything in flight, then frees */

/*
 * Completion rules
 *   read        res = len, or fewer bytes only at end of file / end of stream, or -errno.
 *               A short read before the end is continued by the engine (submitted again for
 *               the rest), so the caller sees one completion for the whole request.
 *   write       res = len, or -errno. A short write is continued the same way.
 *   write_sync  res = len only after the write and the fdatasync have both succeeded.
 *               If the write fails, res is the write's error (not -ECANCELED) and no
 *               fdatasync is reported as done. If the fdatasync fails, res is its error.
 *   Every queued request produces exactly one completion.
 */
#endif
