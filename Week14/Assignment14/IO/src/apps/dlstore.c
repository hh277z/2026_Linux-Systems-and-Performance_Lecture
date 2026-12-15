/*
 * dlstore.c: storing a large download (Level 3).
 *
 * Skeleton: every mode works like DL_BUFFERED (the same as dlstore_base.c): pwrite() into the
 * page cache, fdatasync at the end, then read the file back with O_DIRECT and compare the
 * CRC-32. It is correct, but the whole download passes through the page cache.
 *
 * TODO DL_WINDOW: start the writeback of each window early (sync_file_range) and drop the
 *      pages of a window from the cache once they are on the device (posix_fadvise).
 * TODO DL_DIRECT: open with O_DIRECT and write from 4096-aligned buffers through the uio
 *      engine of Level 1 (src/apps/uio.h), several writes in flight. Handle the last bytes
 *      that do not fill a 4096-byte block.
 * Both: dl_finish must make every byte durable (see dlstore.h) before it returns 0.
 */
#define _GNU_SOURCE
#include "dlstore.h"
#include "../common/crc32.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct dl {
    int fd, mode, err;
    uint64_t size, pos;
    uint32_t crc;
    char *path;
};

struct dl *dl_open(const char *path, uint64_t size, int mode)
{
    struct dl *d = calloc(1, sizeof *d);
    if (!d) {
        return NULL;
    }
    /* TODO Level 3. 현재는 세 모드 모두 같은 buffered 경로로 파일을 연다. */
    d->mode = mode;
    d->size = size;
    d->fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (d->fd < 0) {
        int e = errno;
        free(d);
        errno = e;
        return NULL;
    }
    d->path = strdup(path);
    if (!d->path) {
        dl_close(d);
        errno = ENOMEM;
        return NULL;
    }
    return d;
}

int dl_write(struct dl *d, const void *buf, size_t len)
{
    if (d->err) {
        return d->err;
    }
    if (len > d->size - d->pos) {
        return -EFBIG;
    }
    /* 호출자가 넘긴 원본 바이트의 CRC를 누적한다. */
    d->crc = crc32_update(d->crc, buf, len);
    const char *p = buf;
    size_t n = len;
    off_t off = (off_t)d->pos;
    while (n) {
        ssize_t k = pwrite(d->fd, p, n, off);
        if (k < 0) {
            if (errno == EINTR) {
                continue;
            }
            return d->err = -errno;
        }
        if (k == 0) {
            return d->err = -EIO;
        }
        p += k;
        n -= (size_t)k;
        off += k;
    }
    d->pos += len;
    return 0;
}

/* 검증은 O_DIRECT로 한다. 마지막 읽기는 실제 파일 길이만큼만 반환될 수 있다. */
static int verify_crc(const struct dl *d)
{
    int fd = open(d->path, O_RDONLY | O_DIRECT);
    if (fd < 0) {
        return -errno;
    }
    char *b;
    if (posix_memalign((void **)&b, 4096, 1 << 20)) {
        close(fd);
        return -ENOMEM;
    }
    uint32_t crc = 0;
    uint64_t off = 0;
    int rc = 0;
    while (off < d->size) {
        ssize_t k = pread(fd, b, 1 << 20, (off_t)off);
        if (k < 0) {
            if (errno == EINTR) {
                continue;
            }
            rc = -errno;
            break;
        }
        if (k == 0) {
            break;
        }
        if (off + (uint64_t)k > d->size) {
            k = (ssize_t)(d->size - off);
        }
        crc = crc32_update(crc, b, (size_t)k);
        off += (uint64_t)k;
    }
    free(b);
    close(fd);
    if (rc) {
        return rc;
    }
    return off == d->size && crc == d->crc ? 0 : -EIO;
}

int dl_finish(struct dl *d)
{
    if (d->err) {
        return d->err;
    }
    if (d->pos != d->size) {
        return -EINVAL;
    }
    if (fdatasync(d->fd) < 0) {
        return d->err = -errno;
    }
    return verify_crc(d);
}

void dl_close(struct dl *d)
{
    if (!d) {
        return;
    }
    if (d->fd >= 0) {
        close(d->fd);
    }
    free(d->path);
    free(d);
}
