/*
 * uio.c: asynchronous I/O engine (Level 1).
 *
 * Skeleton: not asynchronous yet. uio_submit runs every queued request right away with one
 * pread, pwrite (and fdatasync), one after another, and uio_wait only hands back the results.
 * It keeps the interface of uio.h, so bin/uiobench and bin/dlsave run with it, but
 *   - there is one system call per request, and only one request is on the device at a time
 *   - a short read or write is returned as it is
 *   - io_uring is not used, so uio_mode returns 0
 *
 * TODO: implement uio.h with liburing (io_uring_queue_init_params, io_uring_get_sqe,
 * io_uring_prep_read / prep_write / prep_fsync, IOSQE_IO_LINK, io_uring_submit,
 * io_uring_submit_and_wait, io_uring_peek_cqe / io_uring_for_each_cqe, io_uring_cq_advance,
 * io_uring_register_buffers), and a thread pool for UIO_THREADS and for kernels where
 * io_uring_queue_init fails with -ENOSYS or -EPERM.
 */
#define _GNU_SOURCE
#include "uio.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { OP_READ, OP_WRITE, OP_WSYNC };

struct req {
    int op, fd;
    char *buf;
    size_t len;
    off_t off;
    uint64_t tag;
};

struct uio {
    unsigned depth, nbufs;
    size_t buf_size;
    char *bufs;
    struct req *q; /* queued, not submitted */
    int nq;
    struct uio_cqe *done; /* completed, not returned */
    int nd;
};

struct uio *uio_open(const struct uio_opt *o)
{
    if (!o || o->depth < 1 || o->depth > 256 || (o->nbufs && !o->buf_size)) {
        errno = EINVAL;
        return NULL;
    }
    if (o->buf_size > SIZE_MAX - 4095) {
        errno = EOVERFLOW;
        return NULL;
    }
    struct uio *u = calloc(1, sizeof *u);
    if (!u) {
        return NULL;
    }
    u->depth = o->depth;
    u->nbufs = o->nbufs;
    u->buf_size = (o->buf_size + 4095) & ~(size_t)4095;
    u->q = calloc(u->depth, sizeof *u->q);
    u->done = calloc(u->depth, sizeof *u->done);
    if (!u->q || !u->done ||
        (u->nbufs && (u->buf_size > SIZE_MAX / u->nbufs ||
                      posix_memalign((void **)&u->bufs, 4096, u->nbufs * u->buf_size)))) {
        free(u->q);
        free(u->done);
        free(u);
        errno = ENOMEM;
        return NULL;
    }
    return u;
}

/* 0은 배포용 동기 스켈레톤을 뜻한다. 구현한 뒤 실제 백엔드를 반환한다. */
int uio_mode(const struct uio *u)
{
    (void)u;
    return 0;
}

void *uio_buf(struct uio *u, unsigned i)
{
    return i < u->nbufs ? u->bufs + (size_t)i * u->buf_size : NULL;
}

int uio_inflight(const struct uio *u)
{
    return u->nq + u->nd;
}

/* 이 단계에서는 메타데이터만 저장한다. 버퍼는 완료를 돌려줄 때까지 유효해야 한다. */
static int queue(struct uio *u, int op, int fd, const void *buf, size_t len, off_t off,
                 uint64_t tag)
{
    if (uio_inflight(u) >= (int)u->depth) {
        return -EBUSY;
    }
    u->q[u->nq++] = (struct req){op, fd, (char *)buf, len, off, tag};
    return 0;
}

int uio_read(struct uio *u, int fd, void *buf, size_t len, off_t off, uint64_t tag)
{
    return queue(u, OP_READ, fd, buf, len, off, tag);
}

int uio_write(struct uio *u, int fd, const void *buf, size_t len, off_t off, uint64_t tag)
{
    return queue(u, OP_WRITE, fd, buf, len, off, tag);
}

int uio_write_sync(struct uio *u, int fd, const void *buf, size_t len, off_t off, uint64_t tag)
{
    return queue(u, OP_WSYNC, fd, buf, len, off, tag);
}

/* 기존 동기 예제의 한 번짜리 전송. short I/O 처리와 비동기 제출은 Level 1 과제다. */
static int64_t run_once(const struct req *r)
{
    ssize_t n;
    if (r->op == OP_READ) {
        n = r->off < 0 ? read(r->fd, r->buf, r->len) : pread(r->fd, r->buf, r->len, r->off);
    } else {
        n = r->off < 0 ? write(r->fd, r->buf, r->len) : pwrite(r->fd, r->buf, r->len, r->off);
    }
    if (n < 0) {
        return -errno;
    }
    if (r->op == OP_WSYNC && fdatasync(r->fd) < 0) {
        return -errno;
    }
    return n;
}

int uio_submit(struct uio *u)
{
    int count = u->nq;
    for (int i = 0; i < count; i++) {
        const struct req *r = &u->q[i];
        u->done[u->nd++] = (struct uio_cqe){.tag = r->tag, .res = run_once(r)};
    }
    u->nq = 0;
    return count;
}

int uio_wait(struct uio *u, struct uio_cqe *out, int min, int max)
{
    if (min < 0 || max < 0 || min > max || min > uio_inflight(u)) {
        return -EINVAL;
    }
    uio_submit(u);
    int n = u->nd < max ? u->nd : max;
    if (n == 0) {
        return 0;
    }
    memcpy(out, u->done, sizeof *out * (size_t)n);
    memmove(u->done, u->done + n, sizeof *out * (size_t)(u->nd - n));
    u->nd -= n;
    return n;
}

void uio_close(struct uio *u)
{
    if (!u) {
        return;
    }
    uio_submit(u);
    free(u->q);
    free(u->done);
    free(u->bufs);
    free(u);
}
