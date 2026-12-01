/*
 * cachestore_inplace.c: the simple way (the baseline for Level 2).
 *
 * One file, slots.dat, with a fixed 16 KB slot for every key. A put
 * overwrites the key's slot in place with one O_DIRECT write (header + value,
 * rounded up to 4 KB). Nothing is ever compacted or deleted, so the store
 * itself writes almost exactly what the app gives it. The eMMC, however, sees
 * small random overwrites all over a large file (lecture p.5, p.28).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "cachestore.h"

#define ALIGN 4096u
#define SLOT  (16u * 1024)

struct slotinfo { uint32_t len; uint8_t used; };

struct cs {
    int fd;
    uint32_t max_keys;
    struct slotinfo *slot;
    uint8_t *buf;
    struct cs_stats stats;
};

struct cs *cs_open(const char *dir, uint64_t budget, uint32_t max_keys)
{
    if ((uint64_t)max_keys * SLOT > budget) { errno = ENOSPC; return NULL; }
    struct cs *s = calloc(1, sizeof *s);
    char p[600];
    snprintf(p, sizeof p, "%s/slots.dat", dir);
    unlink(p);
    s->fd = open(p, O_RDWR | O_CREAT | O_TRUNC | O_DIRECT, 0644);
    if (s->fd < 0) return NULL;
    s->max_keys = max_keys;
    s->slot = calloc(max_keys, sizeof *s->slot);
    if (posix_memalign((void **)&s->buf, ALIGN, SLOT)) return NULL;
    s->stats.disk_bytes = s->stats.max_disk_bytes = (uint64_t)max_keys * SLOT;
    if (fallocate(s->fd, 0, 0, (off_t)s->stats.disk_bytes)) return NULL;   /* reserve, no data written */
    return s;
}

int cs_put(struct cs *s, uint64_t key, const void *val, uint32_t len, int kind)
{
    (void)kind;
    if (key >= s->max_keys || len > CS_MAX_VALUE) return -1;
    uint32_t n = (8 + len + ALIGN - 1) & ~(ALIGN - 1);
    memcpy(s->buf, &key, 8);
    memcpy(s->buf + 8, val, len);
    memset(s->buf + 8 + len, 0, n - 8 - len);
    if (pwrite(s->fd, s->buf, n, (off_t)key * SLOT) != (ssize_t)n) return -1;
    if (s->slot[key].used) s->stats.live_bytes -= s->slot[key].len;
    s->slot[key] = (struct slotinfo){ len, 1 };
    s->stats.live_bytes += len;
    s->stats.user_bytes += len;
    s->stats.app_bytes += n;
    return 0;
}

int cs_get(struct cs *s, uint64_t key, void *buf, uint32_t *len)
{
    if (key >= s->max_keys || !s->slot[key].used) return 1;
    uint32_t l = s->slot[key].len, n = (8 + l + ALIGN - 1) & ~(ALIGN - 1);
    if (pread(s->fd, s->buf, n, (off_t)key * SLOT) != (ssize_t)n) return -1;
    memcpy(buf, s->buf + 8, l);
    *len = l;
    return 0;
}

int cs_del(struct cs *s, uint64_t key)
{
    if (key >= s->max_keys || !s->slot[key].used) return 1;
    s->stats.live_bytes -= s->slot[key].len;
    s->slot[key].used = 0;
    return 0;
}

void cs_stats(struct cs *s, struct cs_stats *out) { *out = s->stats; }

void cs_close(struct cs *s)
{
    close(s->fd);
    free(s->slot);
    free(s->buf);
    free(s);
}
