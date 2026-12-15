/*
 * store.c: where the data lives.
 *
 * Two layers, as in a device without power-loss protection (Week 11):
 *   unit[]  durable copy, one entry per physical 4 KB unit. Data reaches a unit
 *           when its NAND program ends, moves when GC copies it, and is gone
 *           when the block is erased. ftl.c says which unit holds an lpn.
 *   pend[]  newest volatile version of an lpn, still in the SRAM buffer or in a
 *           program that has not finished. A power cut throws it away.
 * A read always sees the newest data: pend[] first, then the mapped unit.
 *
 * Because data follows the mapping, an FTL bug shows up as wrong data:
 * an lpn whose unit was erased while still valid reads back as 0xFF (erased
 * NAND), never as the old contents.
 */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <nbdkit-plugin.h>
#include "emmc.h"

static uint64_t nlpn, nunit;
static uint8_t **unit;    /* NULL = erased or invalid, ZERO = valid and all zero */
static struct ver **pend; /* newest version not yet durable */
static const uint8_t zero_block[BLK];
static uint8_t ff_block[BLK];
#define ZERO ((uint8_t *)zero_block)

int store_init(void)
{
    nlpn = cfg.lpns;
    nunit = (uint64_t)cfg.nblk * cfg.units_per_blk;
    unit = calloc(nunit, sizeof *unit);
    pend = calloc(nlpn, sizeof *pend);
    memset(ff_block, 0xFF, BLK);
    if (!unit || !pend) {
        nbdkit_error("store: out of memory for %lu units", (unsigned long)nunit);
        return -1;
    }
    return 0;
}

/* Newest data of an lpn. *pending = 1 when it is not durable yet. */
const uint8_t *store_latest(uint64_t lba, int *pending)
{
    if (pend[lba]) {
        if (pending) {
            *pending = 1;
        }
        return pend[lba]->data;
    }
    if (pending) {
        *pending = 0;
    }
    uint32_t psa = ftl_lookup(lba);
    if (psa == UNMAPPED) {
        return zero_block; /* never written or trimmed */
    }
    if (psa == LOST) {
        return ff_block;
    }
    return unit[psa] ? unit[psa] : ff_block;
}

/* A host write of len bytes at byte offset boff inside lpn lba. */
struct ver *store_new_version(uint64_t lba, const void *buf, uint32_t boff, uint32_t len,
                              uint64_t seq)
{
    struct ver *v = malloc(sizeof *v);
    if (!v) {
        return NULL;
    }
    v->data = malloc(BLK);
    if (!v->data) {
        free(v);
        return NULL;
    }
    if (boff != 0 || len != BLK) { /* partial unit: read-modify-write */
        memcpy(v->data, store_latest(lba, NULL), BLK);
    }
    memcpy(v->data + boff, buf, len);
    v->lba = lba;
    v->seq = seq;
    v->next = NULL;
    pend[lba] = v;
    return v;
}

static int all_zero(const uint8_t *p)
{
    for (unsigned i = 0; i < BLK; i += 8) {
        if (*(const uint64_t *)(p + i)) {
            return 0;
        }
    }
    return 1;
}

/* The NAND program that holds v at unit psa has finished. Programs on
 * different dies can finish out of order: ftl_commit keeps only the newest. */
void store_commit(struct ver *v, uint32_t psa)
{
    uint64_t lba = v->lba;
    if (ftl_commit(lba, psa, v->seq)) {
        if (all_zero(v->data)) {
            free(v->data);
            unit[psa] = ZERO;
        } else {
            unit[psa] = v->data;
        }
    } else {
        free(v->data);
    }
    if (pend[lba] == v) {
        pend[lba] = NULL;
    }
    free(v);
}

/* TRIM: a pending version older than the trim must not be read any more.
 * It stays in its page and is dropped when its program ends (older seq). */
void store_trim(uint64_t lba)
{
    pend[lba] = NULL;
}

void store_drop_all_pending(void)
{
    memset(pend, 0, nlpn * sizeof *pend);
}

void store_move(uint32_t from, uint32_t to)
{
    unit[to] = unit[from];
    unit[from] = NULL;
}

void store_erase(uint32_t psa)
{
    if (unit[psa] && unit[psa] != ZERO) {
        free(unit[psa]);
    }
    unit[psa] = NULL;
}

/* Durable layer to a sparse raw image (holes for unmapped or zero units). */
int store_save(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return -errno;
    }
    if (ftruncate(fd, (off_t)cfg.size) < 0) {
        close(fd);
        return -errno;
    }
    for (uint64_t b = 0; b < nlpn; b++) {
        uint32_t psa = ftl_lookup(b);
        if (psa >= UNMAPPED - 1 || !unit[psa] || unit[psa] == ZERO) {
            continue;
        }
        if (pwrite(fd, unit[psa], BLK, (off_t)(b * BLK)) != BLK) {
            close(fd);
            return -EIO;
        }
    }
    fsync(fd);
    close(fd);
    return 0;
}

/* Restore after a power cut: the FTL starts empty and every saved unit is
 * written once, in lpn order, as if at the factory (no device time). */
int store_load(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return -errno;
    }
    off_t end = lseek(fd, 0, SEEK_END), pos = 0;
    uint8_t tmp[BLK];
    while (pos < end) {
        off_t d = lseek(fd, pos, SEEK_DATA);
        if (d < 0) {
            break; /* only holes remain */
        }
        off_t h = lseek(fd, d, SEEK_HOLE);
        for (off_t o = d & ~(off_t)(BLK - 1); o < h && (uint64_t)o < cfg.size; o += BLK) {
            if (pread(fd, tmp, BLK, o) != BLK) {
                break;
            }
            if (all_zero(tmp)) {
                continue;
            }
            uint64_t psa = ftl_preload((uint64_t)o / BLK);
            if (psa >= UNMAPPED - 1) {
                close(fd);
                return -ENOSPC;
            }
            unit[psa] = malloc(BLK);
            if (unit[psa]) {
                memcpy(unit[psa], tmp, BLK);
            }
        }
        pos = h;
    }
    close(fd);
    return 0;
}
