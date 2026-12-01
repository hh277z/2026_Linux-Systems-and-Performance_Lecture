/*
 * cachestore.c: log-structured cache store (Assignment 12, Level 2).
 *
 * Values go into records appended to segment files (seg_000001.dat ...), never
 * overwritten in place. An update or delete leaves the old record dead. When
 * the files would take more than the budget, compaction picks a segment,
 * copies its live records to the end of another segment, and deletes the
 * file. With "mount -o discard" ext4 then sends TRIM for the freed blocks, so
 * the eMMC FTL drops them without copying (lecture p.29, p.68).
 *
 * The same ideas as the FTL (lecture p.5, p.23, p.27), one layer up:
 *   segment     = block        record   = page
 *   compaction  = GC           deleting the file + discard = erase
 *
 *   segment size   4 MB, the erase block of emmcsim (p.6). A segment is written
 *                  from start to end in O_DIRECT writes of WBUF bytes.
 *   streams        three open segments: hot, cold, and one for compaction copies
 *
 * The parts marked LEVEL 2 are the policy: where a put goes, when to compact,
 * which segment to compact, and how. The rest (records, index, files) is given.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "cachestore.h"

#define SEG_BYTES   (4u << 20)
#define WBUF        (256u << 10)          /* LEVEL 2 choice: how much to collect before one write (TODO?) */
#define ALIGN       4096u
#define REC_MAGIC   0x43524543u          /* "CREC" */
#define NONE        UINT32_MAX

enum { ST_HOT, ST_COLD, ST_GC, NSTREAM };
enum { SEG_FREE, SEG_OPEN, SEG_SEALED };

struct rec_hdr {                         /* 32 bytes in front of every value */
    uint32_t magic, len;
    uint64_t key, ver;
    uint32_t pad[2];
};

struct ent {                             /* index: where the newest value of a key is */
    uint64_t key, ver;
    uint32_t seg, off, rlen;             /* rlen = header + value, rounded up to 8 */
    uint8_t used;
};

struct seg {
    int state, stream;
    uint32_t used;                       /* bytes appended (the write position) */
    uint32_t live;                       /* bytes of records the index still points to */
    uint64_t mtime;                      /* logical time of the last append or death */
};

struct stream {
    uint32_t seg;                        /* open segment, NONE = none */
    int fd;
    uint8_t *buf;                        /* the 256 KB being filled */
    uint32_t buf_off;                    /* segment offset where buf starts */
};

struct cs {
    char dir[512];
    uint64_t budget;
    uint32_t nseg;                       /* segment slots: budget / 4 MB + streams */
    struct seg *seg;
    struct stream st[NSTREAM];
    struct ent *idx;
    uint32_t imask;
    uint64_t clock, ver;
    uint8_t *rbuf;                       /* one segment, for compaction reads */
    struct cs_stats stats;
    uint32_t files;                      /* segment files that exist now */
};

/* ---------- given: small helpers ---------- */
static uint32_t rlen_of(uint32_t len) { return (uint32_t)((sizeof(struct rec_hdr) + len + 7) & ~7u); }

static void seg_path(struct cs *s, uint32_t id, char *out, size_t n)
{
    snprintf(out, n, "%s/seg_%06u.dat", s->dir, id);
}

static uint64_t hashk(uint64_t k) { k ^= k >> 33; k *= 0xff51afd7ed558ccdull; k ^= k >> 33; return k; }

static struct ent *idx_find(struct cs *s, uint64_t key, int create)
{
    for (uint32_t i = (uint32_t)hashk(key) & s->imask;; i = (i + 1) & s->imask) {
        struct ent *e = &s->idx[i];
        if (e->used && e->key == key) return e;
        if (!e->used) {
            if (!create) return NULL;
            memset(e, 0, sizeof *e);
            e->used = 1;
            e->key = key;
            e->seg = NONE;
            return e;
        }
    }
}

/* Linear probing: deleting means re-inserting the rest of the cluster. */
static void idx_remove(struct cs *s, struct ent *e)
{
    uint32_t i = (uint32_t)(e - s->idx);
    s->idx[i].used = 0;
    for (uint32_t j = (i + 1) & s->imask; s->idx[j].used; j = (j + 1) & s->imask) {
        struct ent tmp = s->idx[j];
        s->idx[j].used = 0;
        struct ent *n = idx_find(s, tmp.key, 1);
        *n = tmp;
    }
}

static void disk_add(struct cs *s, int delta_files)
{
    s->files = (uint32_t)((int)s->files + delta_files);
    s->stats.disk_bytes = (uint64_t)s->files * SEG_BYTES;
    if (s->stats.disk_bytes > s->stats.max_disk_bytes) s->stats.max_disk_bytes = s->stats.disk_bytes;
}

/* Write the filled part of a stream's buffer (rounded up to 4 KB) at its offset. */
static int flush_buf(struct cs *s, struct stream *t)
{
    struct seg *g = &s->seg[t->seg];
    uint32_t fill = g->used - t->buf_off;
    if (!fill) return 0;
    uint32_t n = (fill + ALIGN - 1) & ~(ALIGN - 1);
    memset(t->buf + fill, 0, n - fill);
    if (pwrite(t->fd, t->buf, n, t->buf_off) != (ssize_t)n) return -1;
    s->stats.app_bytes += n;
    return 0;
}

/* ---------- given: segments ---------- */
static int seal(struct cs *s, int k)
{
    struct stream *t = &s->st[k];
    if (t->seg == NONE) return 0;
    int rc = flush_buf(s, t);
    close(t->fd);
    s->seg[t->seg].state = SEG_SEALED;
    t->seg = NONE;
    t->fd = -1;
    return rc;
}

static int open_seg(struct cs *s, int k)
{
    uint32_t id = NONE;
    for (uint32_t i = 0; i < s->nseg; i++)
        if (s->seg[i].state == SEG_FREE) { id = i; break; }
    if (id == NONE) { errno = ENOSPC; return -1; }
    char p[600];
    seg_path(s, id, p, sizeof p);
    int fd = open(p, O_RDWR | O_CREAT | O_TRUNC | O_DIRECT, 0644);
    if (fd < 0) return -1;
    struct stream *t = &s->st[k];
    t->seg = id;
    t->fd = fd;
    t->buf_off = 0;
    s->seg[id] = (struct seg){ SEG_OPEN, k, 0, 0, s->clock };
    disk_add(s, 1);
    return 0;
}

/* Delete a segment file whose records are all dead (or copied). */
static void drop_seg(struct cs *s, uint32_t id)
{
    char p[600];
    seg_path(s, id, p, sizeof p);
    unlink(p);
    s->seg[id].state = SEG_FREE;
    s->seg[id].used = s->seg[id].live = 0;
    disk_add(s, -1);
}

static void kill_rec(struct cs *s, struct ent *e)
{
    if (e->seg == NONE) return;
    s->seg[e->seg].live -= e->rlen;
    s->seg[e->seg].mtime = s->clock;
    s->stats.live_bytes -= e->rlen;
}

/* Append one record to stream k. The caller made sure there is room on disk. */
static int append(struct cs *s, int k, uint64_t key, uint64_t ver, const void *val, uint32_t len, struct ent *e)
{
    struct stream *t = &s->st[k];
    uint32_t rl = rlen_of(len);
    if (t->seg != NONE && s->seg[t->seg].used + rl > SEG_BYTES && seal(s, k)) return -1;
    if (t->seg == NONE && open_seg(s, k)) return -1;
    struct seg *g = &s->seg[t->seg];
    if (g->used + rl - t->buf_off > WBUF) {          /* buffer full: write it, start the next one */
        if (flush_buf(s, t)) return -1;
        uint32_t keep = (g->used - t->buf_off) & (ALIGN - 1);   /* partial 4 KB stays in the buffer */
        uint32_t base = (g->used - t->buf_off) & ~(ALIGN - 1);
        memmove(t->buf, t->buf + base, keep);
        t->buf_off += base;
    }
    struct rec_hdr h = { REC_MAGIC, len, key, ver, { 0, 0 } };
    uint8_t *p = t->buf + (g->used - t->buf_off);
    memcpy(p, &h, sizeof h);
    memcpy(p + sizeof h, val, len);
    kill_rec(s, e);
    e->seg = t->seg;
    e->off = g->used;
    e->rlen = rl;
    e->ver = ver;
    g->used += rl;
    g->live += rl;
    g->mtime = s->clock;
    s->stats.live_bytes += rl;
    return 0;
}

/* Read the record of e into out (value only). */
static int read_rec(struct cs *s, const struct ent *e, void *out, uint32_t *len)
{
    for (int k = 0; k < NSTREAM; k++) {               /* still in an open buffer? */
        struct stream *t = &s->st[k];
        if (t->seg == e->seg && e->off >= t->buf_off) {
            const struct rec_hdr *h = (const void *)(t->buf + (e->off - t->buf_off));
            memcpy(out, (const uint8_t *)h + sizeof *h, h->len);
            *len = h->len;
            return 0;
        }
    }
    char p[600];
    seg_path(s, e->seg, p, sizeof p);
    int fd = open(p, O_RDONLY | O_DIRECT);
    if (fd < 0) return -1;
    uint32_t a = e->off & ~(ALIGN - 1), end = (e->off + e->rlen + ALIGN - 1) & ~(ALIGN - 1);
    uint8_t *b;
    if (posix_memalign((void **)&b, ALIGN, end - a)) { close(fd); return -1; }
    ssize_t n = pread(fd, b, end - a, a);
    close(fd);
    const struct rec_hdr *h = (const void *)(b + (e->off - a));
    int rc = n == (ssize_t)(end - a) && h->magic == REC_MAGIC ? 0 : -1;
    if (!rc) { memcpy(out, (const uint8_t *)h + sizeof *h, h->len); *len = h->len; }
    free(b);
    return rc;
}

/* ===================== LEVEL 2: the policy ===================== */

/* Which stream a put goes to: ST_HOT, ST_COLD (or ST_GC, which compaction uses).
 * kind is the app's hint, CS_HOT (EPG, updated often) or CS_COLD (thumbnails).
 * TODO: does it help to keep hot and cold values in different segments (p.27)? */
static int stream_for(int kind)
{
    (void)kind;
    return ST_COLD;
}

/* Compact before a new segment would push the files over the budget. Keep one
 * segment of room for the copies themselves. */
static int need_compaction(struct cs *s)
{
    return (uint64_t)(s->files + 2) * SEG_BYTES > s->budget;
}

/* Return the sealed segment (state SEG_SEALED) to compact next, or -1.
 * s->seg[i].live is the bytes still pointed to by the index, s->seg[i].mtime
 * the logical time of its last append or death, s->clock now (p.27).
 * TODO */
static int pick_victim(struct cs *s)
{
    (void)s;
    return -1;
}

/* Copy the live records of segment v to the compaction stream (append with
 * ST_GC), then delete the segment file (drop_seg). A record is live when the
 * index entry of its key points to this segment and this offset.
 * Read the whole segment into s->rbuf with one pread (O_DIRECT: 4 KB aligned).
 * Records follow each other: struct rec_hdr, then the value, each rounded up
 * to 8 bytes (rlen_of). Count copied bytes in s->stats.copied_bytes and the
 * segment in s->stats.compactions.
 * TODO */
static int compact(struct cs *s, uint32_t v)
{
    (void)s; (void)v;
    (void)drop_seg;                      /* you will need it here */
    return -1;
}

/* =============================================================== */

static int make_room(struct cs *s)
{
    int guard = 0;
    while (need_compaction(s) && guard++ < (int)s->nseg) {
        int v = pick_victim(s);
        if (v < 0) break;
        if (compact(s, (uint32_t)v)) return -1;
    }
    return 0;
}

struct cs *cs_open(const char *dir, uint64_t budget, uint32_t max_keys)
{
    struct cs *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    snprintf(s->dir, sizeof s->dir, "%s", dir);
    s->budget = budget;
    s->nseg = (uint32_t)(budget / SEG_BYTES) + NSTREAM + 2;
    s->seg = calloc(s->nseg, sizeof *s->seg);
    uint32_t sz = 1;
    while (sz < 2 * max_keys) sz <<= 1;
    s->imask = sz - 1;
    s->idx = calloc(sz, sizeof *s->idx);
    if (posix_memalign((void **)&s->rbuf, ALIGN, SEG_BYTES)) return NULL;
    for (int k = 0; k < NSTREAM; k++) {
        s->st[k].seg = NONE;
        s->st[k].fd = -1;
        if (posix_memalign((void **)&s->st[k].buf, ALIGN, WBUF + ALIGN)) return NULL;
    }
    if (!s->seg || !s->idx) return NULL;
    for (uint32_t i = 0; i < s->nseg; i++) {          /* a cache starts empty */
        char p[600];
        seg_path(s, i, p, sizeof p);
        unlink(p);
    }
    return s;
}

int cs_put(struct cs *s, uint64_t key, const void *val, uint32_t len, int kind)
{
    if (len > CS_MAX_VALUE) return -1;
    s->clock++;
    int k = stream_for(kind);
    struct stream *t = &s->st[k];
    int needs_new = t->seg == NONE || s->seg[t->seg].used + rlen_of(len) > SEG_BYTES;
    if (needs_new && make_room(s)) return -1;
    struct ent *e = idx_find(s, key, 1);
    if (append(s, k, key, ++s->ver, val, len, e)) return -1;
    s->stats.user_bytes += len;
    return 0;
}

int cs_get(struct cs *s, uint64_t key, void *buf, uint32_t *len)
{
    struct ent *e = idx_find(s, key, 0);
    if (!e || e->seg == NONE) return 1;
    return read_rec(s, e, buf, len);
}

int cs_del(struct cs *s, uint64_t key)
{
    s->clock++;
    struct ent *e = idx_find(s, key, 0);
    if (!e) return 1;
    kill_rec(s, e);
    idx_remove(s, e);
    return 0;
}

void cs_stats(struct cs *s, struct cs_stats *out) { *out = s->stats; }

void cs_close(struct cs *s)
{
    for (int k = 0; k < NSTREAM; k++) {
        seal(s, k);
        free(s->st[k].buf);
    }
    free(s->rbuf);
    free(s->idx);
    free(s->seg);
    free(s);
}
