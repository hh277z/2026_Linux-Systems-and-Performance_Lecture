/*
 * cachestore.h: a key-value cache for a TV service (Assignment 12, Level 2).
 *
 * Think of the EPG and thumbnail cache of a webOS app: many small values,
 * some updated all the time (EPG entries of the channels being watched),
 * most written once and read now and then (thumbnails). It is a cache: after
 * a restart it starts empty, so nothing needs fsync.
 *
 * Two implementations share this interface:
 *   cachestore_inplace.c  one big file, a fixed slot per key, overwrite in place
 *   cachestore.c          log-structured: append to segment files, compact, delete
 * cachebench.c drives either one and checks every value it reads back.
 */
#ifndef CACHESTORE_H
#define CACHESTORE_H

#include <stdint.h>

enum cs_kind { CS_HOT, CS_COLD };  /* hint from the app: updated often, or written once */

struct cs_stats {
    uint64_t user_bytes;           /* value bytes passed to cs_put */
    uint64_t app_bytes;            /* bytes the store wrote to its files (records, copies, padding) */
    uint64_t copied_bytes;         /* part of app_bytes written by compaction */
    uint64_t compactions;          /* segments compacted */
    uint64_t disk_bytes, max_disk_bytes;   /* space the store's files take now, and the most so far */
    uint64_t live_bytes;           /* record bytes of current values */
};

struct cs;
/* dir: directory for the store's files. budget: the files may never take more. */
struct cs *cs_open(const char *dir, uint64_t budget, uint32_t max_keys);
int  cs_put(struct cs *s, uint64_t key, const void *val, uint32_t len, int kind);
int  cs_get(struct cs *s, uint64_t key, void *buf, uint32_t *len);   /* 0 ok, 1 missing, -1 error */
int  cs_del(struct cs *s, uint64_t key);
void cs_stats(struct cs *s, struct cs_stats *out);
void cs_close(struct cs *s);

#define CS_MAX_VALUE (16u * 1024 - 64)   /* a thumbnail fits in 16 KB */

#endif
