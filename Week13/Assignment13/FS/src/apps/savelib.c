/* savelib.c: Level 2. Save settings atomically and keep the log within its loss window.
 *
 * This version works while the power stays on, and fails both rules in savelib.h:
 *   - sl_save rewrites <dir>/settings in place and returns before anything is durable.
 *     A power cut leaves an empty, partial or older file (Week 13 lab, exercise 2).
 *   - sl_log_append writes each record into the page cache and never makes it durable.
 *     A power cut loses up to the last 30 seconds of records, and a record can be cut in half.
 *
 * What to build
 *   - sl_save: the new content must be durable when sl_save returns, and a cut at any moment must
 *     leave either the old or the new content. Think about which fsync makes what durable.
 *   - sl_load: refuse a damaged file (a header with a checksum helps).
 *   - The log: make records durable in batches, at the latest when window_bytes of later records
 *     have been appended or window_ms have passed. tools/l2_check.sh measures e2e = NAND bytes /
 *     app bytes over the whole run and wants 2.5 or less: one fdatasync per record is correct but
 *     far too expensive (Week 13 lab, exercise 1). A timer thread can cover a quiet log.
 *   - sl_log_scan: frame each record so a scan after a cut can stop at the first record that is
 *     incomplete or damaged (a magic number, a length, a sequence number, a checksum).
 *
 * Helpers: ../common/crc32.h (crc32), write_all and pwrite_all below.
 */
#define _GNU_SOURCE
#include "savelib.h"
#include "../common/crc32.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int write_all(int fd, const void *p, size_t n)
{
    const char *c = p;
    while (n) {
        ssize_t w = write(fd, c, n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        c += w; n -= (size_t)w;
    }
    return 0;
}

static __attribute__((unused)) int pwrite_all(int fd, const void *p, size_t n, off_t off)
{
    const char *c = p;
    while (n) {
        ssize_t w = pwrite(fd, c, n, off);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        c += w; n -= (size_t)w; off += w;
    }
    return 0;
}

/* ---------- settings ---------- */

int sl_save(const char *dir, const void *buf, size_t len)
{
    char path[512];
    if (len > SL_MAX) return -1;
    snprintf(path, sizeof path, "%s/settings", dir);
    /* TODO: atomic and durable replace */
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    if (write_all(fd, buf, len)) { close(fd); return -1; }
    return close(fd);
}

int sl_load(const char *dir, void *buf, size_t cap)
{
    char path[512];
    snprintf(path, sizeof path, "%s/settings", dir);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, cap);
    close(fd);
    /* TODO: refuse a damaged file */
    return n > 0 ? (int)n : -1;
}

/* ---------- log ---------- */

struct sl_log {
    int fd;
    size_t window_bytes;
    unsigned window_ms;
    /* TODO: a batch buffer, its age, a lock and a timer thread if you use one */
};

sl_log *sl_log_open(const char *path, size_t window_bytes, unsigned window_ms)
{
    sl_log *l = calloc(1, sizeof *l);
    if (!l) return NULL;
    l->fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (l->fd < 0) { free(l); return NULL; }
    l->window_bytes = window_bytes;
    l->window_ms = window_ms;
    /* TODO: after a power cut, continue after the last good record */
    return l;
}

int sl_log_append(sl_log *l, const void *rec, size_t len)
{
    uint32_t n = (uint32_t)len;
    if (len > SL_MAX) return -1;
    /* TODO: frame the record, batch it, make the batch durable within the window */
    if (write_all(l->fd, &n, sizeof n) || write_all(l->fd, rec, len)) return -1;
    return 0;
}

int sl_log_close(sl_log *l)
{
    if (!l) return 0;
    int r = fdatasync(l->fd);
    close(l->fd);
    free(l);
    return r;
}

int sl_log_scan(const char *path, int (*cb)(const void *rec, size_t len, void *arg), void *arg)
{
    static char data[SL_MAX];
    uint32_t n;
    int fd = open(path, O_RDONLY), count = 0;
    if (fd < 0) return -1;
    /* TODO: stop at the first incomplete or damaged record */
    while (read(fd, &n, sizeof n) == (ssize_t)sizeof n && n <= SL_MAX && read(fd, data, n) == (ssize_t)n) {
        if (cb && cb(data, n, arg)) break;
        count++;
    }
    close(fd);
    return count;
}
