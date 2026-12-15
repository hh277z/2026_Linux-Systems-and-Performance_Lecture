/*
 * uiotest: checks that src/apps/uio.c keeps the rules of uio.h.
 *
 *   uiotest <dir> [threads]     test files are made in <dir>; "threads" sets UIO_THREADS
 *
 * Each test prints PASS, FAIL (with the reason) or SKIP. The last line is
 *   uiotest: mode=<uring|threads|skeleton> pass=<n> fail=<n> skip=<n>
 */
#define _GNU_SOURCE
#include "uio.h"
#include "common.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

static int npass, nfail, nskip, flags;
static char dir[512];
static const char *mode_name = "?";

#define FAIL(...)                                                                                  \
    do {                                                                                           \
        printf("FAIL %-14s ", name);                                                               \
        printf(__VA_ARGS__);                                                                       \
        printf("\n");                                                                              \
        nfail++;                                                                                   \
        return;                                                                                    \
    } while (0)
#define PASS()                                                                                     \
    do {                                                                                           \
        printf("PASS %s\n", name);                                                                 \
        npass++;                                                                                   \
        return;                                                                                    \
    } while (0)
#define SKIP(why)                                                                                  \
    do {                                                                                           \
        printf("SKIP %-14s %s\n", name, why);                                                      \
        nskip++;                                                                                   \
        return;                                                                                    \
    } while (0)

static uint8_t pat(uint64_t off)
{
    uint64_t x = off * 0x9E3779B97F4A7C15ull;
    return (uint8_t)(x >> 56) ^ (uint8_t)off;
}

static int make_file(const char *path, uint64_t size)
{
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return -1;
    }
    char *b = malloc(1 << 20);
    for (uint64_t o = 0; o < size; o += 1 << 20) {
        uint64_t n = size - o < (1 << 20) ? size - o : (1 << 20);
        for (uint64_t i = 0; i < n; i++) {
            b[i] = (char)pat(o + i);
        }
        if (pwrite(fd, b, n, (off_t)o) != (ssize_t)n) {
            free(b);
            close(fd);
            return -1;
        }
    }
    free(b);
    fsync(fd);
    return fd;
}

static int check_data(const char *b, uint64_t off, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if ((uint8_t)b[i] != pat(off + i)) {
            return 0;
        }
    }
    return 1;
}

static struct uio *open_u(unsigned depth, unsigned nbufs, size_t bsz, int extra)
{
    struct uio_opt o = {depth, nbufs, bsz, flags | extra};
    return uio_open(&o);
}

/* random reads of random sizes, completions checked by tag */
static void t_order(const char *name, int direct, int extra, int total, int depth, int maxsz)
{
    char path[600];
    snprintf(path, sizeof path, "%s/order.dat", dir);
    uint64_t size = 16 << 20;
    int fd0 = make_file(path, size);
    if (fd0 < 0) {
        FAIL("cannot create %s", path);
    }
    close(fd0);
    int fd = open(path, O_RDONLY | (direct ? O_DIRECT : 0));
    if (fd < 0) {
        if (direct) {
            SKIP("O_DIRECT not supported here");
        }
        FAIL("open");
    }
    unsigned nb = (unsigned)depth;
    struct uio *u = open_u((unsigned)depth, nb, (size_t)maxsz, extra);
    if (!u) {
        FAIL("uio_open: %s", strerror(errno));
    }
    struct {
        uint64_t off;
        size_t len;
        int busy;
    } *slot = calloc((size_t)depth, sizeof *slot);
    uint64_t rng = 12345;
    int issued = 0, done = 0, seen_bad = 0;
    struct uio_cqe c[64];
    while (done < total) {
        int q = 0;
        for (int i = 0; i < depth && issued < total; i++) {
            if (slot[i].busy) {
                continue;
            }
            size_t len = direct ? (size_t)(1 + rng_next(&rng) % (uint64_t)(maxsz / 4096)) * 4096
                                : (size_t)(1 + rng_next(&rng) % (uint64_t)maxsz);
            uint64_t off = direct ? (rng_next(&rng) % ((size - len) / 4096)) * 4096
                                  : rng_next(&rng) % (size - len);
            slot[i] = (typeof(*slot)){off, len, 1};
            int rc = uio_read(u, fd, uio_buf(u, (unsigned)i), len, (off_t)off, (uint64_t)i + 1000);
            if (rc) {
                FAIL("uio_read returned %d with %d in flight", rc, uio_inflight(u));
            }
            issued++;
            q++;
        }
        if (q && uio_submit(u) < 0) {
            FAIL("uio_submit");
        }
        int n = uio_wait(u, c, 1, (int)(1 + rng_next(&rng) % 64));
        if (n < 1) {
            FAIL("uio_wait returned %d", n);
        }
        for (int k = 0; k < n; k++) {
            int64_t i = (int64_t)c[k].tag - 1000;
            if (i < 0 || i >= depth || !slot[i].busy) {
                seen_bad++;
                continue;
            }
            if (c[k].res != (int64_t)slot[i].len) {
                FAIL("tag %lu: res %ld, expected %zu",
                     (unsigned long)c[k].tag,
                     (long)c[k].res,
                     slot[i].len);
            }
            if (!check_data(uio_buf(u, (unsigned)i), slot[i].off, slot[i].len)) {
                FAIL("tag %lu: wrong data at offset %lu",
                     (unsigned long)c[k].tag,
                     (unsigned long)slot[i].off);
            }
            slot[i].busy = 0;
            done++;
        }
        if (seen_bad) {
            FAIL("unknown or repeated tag in a completion");
        }
    }
    if (uio_inflight(u) != 0) {
        FAIL("uio_inflight %d after all completions", uio_inflight(u));
    }
    if (uio_wait(u, c, 0, 8) != 0) {
        FAIL("uio_wait(min 0) returned a completion that was never queued");
    }
    uio_close(u);
    close(fd);
    free(slot);
    PASS();
}

static int one(struct uio *u, struct uio_cqe *c)
{
    if (uio_submit(u) < 0) {
        return -1;
    }
    int n = uio_wait(u, c, 1, 1);
    return n == 1 ? 0 : -1;
}

static void t_eof(const char *name)
{
    char path[600];
    snprintf(path, sizeof path, "%s/eof.dat", dir);
    int fd = make_file(path, 10000);
    if (fd < 0) {
        FAIL("create");
    }
    struct uio *u = open_u(4, 0, 0, 0);
    if (!u) {
        FAIL("uio_open");
    }
    char *b = malloc(16384);
    struct uio_cqe c;
    uio_read(u, fd, b, 16384, 0, 1);
    if (one(u, &c) || c.tag != 1 || c.res != 10000) {
        FAIL("read 16384 at 0 of a 10000-byte file: res %ld (expected 10000)", (long)c.res);
    }
    if (!check_data(b, 0, 10000)) {
        FAIL("wrong data");
    }
    uio_read(u, fd, b, 4096, 9000, 2);
    if (one(u, &c) || c.res != 1000) {
        FAIL("read 4096 at 9000: res %ld (expected 1000)", (long)c.res);
    }
    uio_read(u, fd, b, 4096, 20000, 3);
    if (one(u, &c) || c.res != 0) {
        FAIL("read past the end: res %ld (expected 0)", (long)c.res);
    }
    uio_close(u);
    close(fd);
    free(b);
    PASS();
}

struct pw {
    int fd, pieces, piece;
};
static void *pipe_writer(void *a)
{
    struct pw *w = a;
    char b[4096];
    uint64_t off = 0;
    for (int i = 0; i < w->pieces; i++) {
        for (int k = 0; k < w->piece; k++) {
            b[k] = (char)pat(off + (uint64_t)k);
        }
        if (write(w->fd, b, (size_t)w->piece) != w->piece) {
            break;
        }
        off += (uint64_t)w->piece;
        sleep_us(500);
    }
    close(w->fd);
    w->fd = -1;
    return NULL;
}

/* a pipe gives short reads: the engine must continue until len bytes or the end */
static int check_pipe_reads(struct uio *u, int fd, char *buf, char *why, size_t size)
{
    const size_t want = 50000;
    const size_t total = 70000;
    struct uio_cqe c = {0};

    uio_read(u, fd, buf, want, -1, 11);
    if (one(u, &c) || c.tag != 11 || c.res != (int64_t)want) {
        snprintf(why,
                 size,
                 "pipe read: tag %lu res %ld (expected 11 and %zu)",
                 (unsigned long)c.tag,
                 (long)c.res,
                 want);
        return 0;
    }
    uio_read(u, fd, buf + want, 65536, -1, 12);
    if (one(u, &c) || c.tag != 12 || c.res != (int64_t)(total - want) ||
        !check_data(buf, 0, total)) {
        snprintf(why,
                 size,
                 "pipe at EOF: expected tag 12 and %zu remaining bytes with correct data",
                 total - want);
        return 0;
    }
    uio_read(u, fd, buf, 4096, -1, 13);
    if (one(u, &c) || c.tag != 13 || c.res != 0) {
        snprintf(why, size, "read after EOF: expected tag 13 and 0 bytes");
        return 0;
    }
    return 1;
}

static void t_pipe(const char *name)
{
    int p[2];
    if (pipe(p)) {
        FAIL("pipe");
    }
    struct uio *u = open_u(4, 0, 0, 0);
    /* 두 번째 요청은 버퍼의 50,000번째 바이트부터 최대 65,536바이트를 읽는다. */
    char *buf = calloc(1, 50000 + 65536);
    struct pw writer = {p[1], 100, 700};
    pthread_t thread;
    if (!u || !buf || pthread_create(&thread, NULL, pipe_writer, &writer)) {
        if (u) {
            uio_close(u);
        }
        free(buf);
        close(p[0]);
        close(p[1]);
        FAIL("pipe setup");
    }
    char why[192];
    int ok = check_pipe_reads(u, p[0], buf, why, sizeof why);
    /* 스켈레톤이 첫 읽기에서 실패해도 writer가 스택을 계속 참조하지 않게 한다. */
    uio_close(u);
    if (!ok) {
        pthread_cancel(thread);
    }
    pthread_join(thread, NULL);
    close(p[0]);
    if (writer.fd >= 0) {
        close(writer.fd);
    }
    free(buf);
    if (!ok) {
        FAIL("%s", why);
    }
    PASS();
}

static void t_wsync(const char *name)
{
    char path[600];
    snprintf(path, sizeof path, "%s/wsync.dat", dir);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        FAIL("create");
    }
    struct uio *u = open_u(8, 0, 0, 0);
    if (!u) {
        FAIL("uio_open");
    }
    size_t n = 1 << 20;
    char *b = malloc(n), *r = malloc(n);
    for (size_t i = 0; i < n; i++) {
        b[i] = (char)pat(i);
    }
    struct uio_cqe c[8];
    uio_write_sync(u, fd, b, n / 2, 0, 21);
    uio_write(u, fd, b + n / 2, n / 2, (off_t)(n / 2), 22);
    uio_submit(u);
    int got = 0, ok21 = 0, ok22 = 0;
    while (got < 2) {
        int k = uio_wait(u, c, 1, 8);
        if (k < 1) {
            FAIL("uio_wait %d", k);
        }
        for (int i = 0; i < k; i++) {
            if (c[i].tag == 21 && c[i].res == (int64_t)(n / 2)) {
                ok21++;
            } else if (c[i].tag == 22 && c[i].res == (int64_t)(n / 2)) {
                ok22++;
            } else {
                FAIL("tag %lu res %ld", (unsigned long)c[i].tag, (long)c[i].res);
            }
        }
        got += k;
    }
    if (ok21 != 1 || ok22 != 1) {
        FAIL("expected one completion per request");
    }
    if (uio_wait(u, c, 0, 8) != 0) {
        FAIL(
            "an extra completion after write_sync (the fdatasync must not be reported on its own)");
    }
    if (pread(fd, r, n, 0) != (ssize_t)n || memcmp(b, r, n)) {
        FAIL("data read back differs");
    }
    uio_close(u);
    close(fd);
    free(b);
    free(r);
    PASS();
}

static void t_wsync_badf(const char *name)
{
    char path[600];
    snprintf(path, sizeof path, "%s/wsync.dat", dir);
    int fd = open(path, O_RDONLY | O_CREAT, 0644);
    if (fd < 0) {
        FAIL("open");
    }
    struct uio *u = open_u(8, 0, 0, 0);
    if (!u) {
        FAIL("uio_open");
    }
    char b[4096] = {1};
    struct uio_cqe c[8];
    uio_write_sync(u, fd, b, sizeof b, 0, 31);
    if (one(u, c)) {
        FAIL("no completion");
    }
    if (c[0].tag != 31) {
        FAIL("tag %lu", (unsigned long)c[0].tag);
    }
    if (c[0].res == -ECANCELED) {
        FAIL("res -ECANCELED: the write failed, so its own error must be returned");
    }
    if (c[0].res != -EBADF) {
        FAIL("write_sync on a read-only fd: res %ld (expected %d, -EBADF)", (long)c[0].res, -EBADF);
    }
    sleep_us(20000);
    if (uio_wait(u, c, 0, 8) != 0) {
        FAIL("an extra completion after a failed write_sync");
    }
    uio_write(u, fd, b, sizeof b, 0, 32);
    if (one(u, c) || c[0].res != -EBADF) {
        FAIL("write on a read-only fd: res %ld", (long)c[0].res);
    }
    uio_close(u);
    close(fd);
    PASS();
}

/* the device fills up in the middle of a write_sync */
static void t_wsync_nospc(const char *name)
{
    char mnt[600], path[700];
    snprintf(mnt, sizeof mnt, "%s/small", dir);
    mkdir(mnt, 0755);
    if (geteuid() != 0 || mount("tmpfs", mnt, "tmpfs", 0, "size=1m")) {
        SKIP("needs root to mount a 1 MiB tmpfs");
    }
    snprintf(path, sizeof path, "%s/f", mnt);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    struct uio *u = open_u(4, 0, 0, 0);
    size_t n = 2 << 20;
    char *b = calloc(1, n);
    struct uio_cqe c[4];
    int ok = fd >= 0 && u;
    int64_t res = 0;
    if (ok) {
        uio_write_sync(u, fd, b, n, 0, 41);
        ok = one(u, c) == 0 && c[0].tag == 41;
        res = c[0].res;
        sleep_us(20000);
        if (ok && uio_wait(u, c, 0, 4) != 0) {
            ok = -1;
        }
    }
    if (u) {
        uio_close(u);
    }
    if (fd >= 0) {
        close(fd);
    }
    free(b);
    umount(mnt);
    rmdir(mnt);
    if (ok == -1) {
        FAIL("an extra completion after write_sync");
    }
    if (!ok) {
        FAIL("no completion");
    }
    if (res != -ENOSPC) {
        FAIL("2 MiB write_sync on a 1 MiB file system: res %ld (expected %d, -ENOSPC)",
             (long)res,
             -ENOSPC);
    }
    PASS();
}

static void t_busy(const char *name)
{
    char path[600];
    snprintf(path, sizeof path, "%s/order.dat", dir);
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        FAIL("open");
    }
    struct uio *u = open_u(4, 4, 4096, 0);
    if (!u) {
        FAIL("uio_open");
    }
    struct uio_cqe c[8];
    for (int i = 0; i < 4; i++) {
        if (uio_read(u, fd, uio_buf(u, (unsigned)i), 4096, i * 4096, (uint64_t)i)) {
            FAIL("read %d refused", i);
        }
    }
    int rc = uio_read(u, fd, uio_buf(u, 0), 4096, 0, 9);
    if (rc != -EBUSY) {
        FAIL("5th request with depth 4: %d (expected -EBUSY)", rc);
    }
    if (uio_inflight(u) != 4) {
        FAIL("uio_inflight %d (expected 4)", uio_inflight(u));
    }
    int got = 0;
    while (got < 4) { /* nothing submitted yet: uio_wait must submit */
        int k = uio_wait(u, c, 1, 8);
        if (k < 1) {
            FAIL("uio_wait %d", k);
        }
        got += k;
    }
    if (uio_inflight(u) != 0) {
        FAIL("uio_inflight %d after the completions", uio_inflight(u));
    }
    if (uio_read(u, fd, uio_buf(u, 0), 4096, 0, 10)) {
        FAIL("a request after the completions was refused");
    }
    uio_close(u);
    close(fd);
    PASS();
}

/* close with requests in flight must wait for them */
static void t_close(const char *name)
{
    char path[600];
    snprintf(path, sizeof path, "%s/order.dat", dir);
    int fd = open(path, O_RDONLY);
    struct uio *u = open_u(16, 16, 65536, 0);
    if (fd < 0 || !u) {
        FAIL("open");
    }
    for (int i = 0; i < 16; i++) {
        uio_read(u, fd, uio_buf(u, (unsigned)i), 65536, (off_t)i * 65536, (uint64_t)i);
    }
    uio_submit(u);
    uio_close(u);
    close(fd);
    PASS();
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: uiotest <dir> [threads]\n");
        return 2;
    }
    snprintf(dir, sizeof dir, "%s", argv[1]);
    mkdir(dir, 0755);
    if (argc > 2 && !strcmp(argv[2], "threads")) {
        flags |= UIO_THREADS;
    }
    struct uio_opt o = {4, 0, 0, flags};
    struct uio *u = uio_open(&o);
    if (!u) {
        printf("FAIL open           uio_open: %s\n", strerror(errno));
        return 1;
    }
    mode_name = uio_mode(u) == UIO_MODE_URING     ? "uring"
                : uio_mode(u) == UIO_MODE_THREADS ? "threads"
                                                  : "skeleton";
    uio_close(u);
    t_order("order", 0, 0, 4000, 32, 256 * 1024);
    t_order("order_direct", 1, 0, 4000, 32, 256 * 1024);
    t_order("fixed_bufs", 1, UIO_FIXED_BUFS, 2000, 16, 128 * 1024);
    t_order("many", 0, 0, 20000, 64, 8192);
    t_eof("eof");
    t_pipe("short_read");
    t_wsync("write_sync");
    t_wsync_badf("write_sync_err");
    t_wsync_nospc("write_sync_full");
    t_busy("depth");
    t_close("close");
    printf("uiotest: mode=%s pass=%d fail=%d skip=%d\n", mode_name, npass, nfail, nskip);
    return nfail ? 1 : 0;
}
