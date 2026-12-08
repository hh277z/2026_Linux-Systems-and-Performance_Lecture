/* jlog.c: Level 1. Make transactions all-or-nothing across a power cut.
 *
 * This version works while the power stays on: jl_put writes the slot to its home location in
 * <dir>/table at once, and jl_commit calls fdatasync. A power cut in the middle of a transaction
 * leaves some slots new and others old, and jtest check reports "mixed".
 *
 * * Build a write-ahead journal instead, as jbd2 does for ext4:
 *   - jl_put only stages the value in memory.
 *   - jl_commit writes the staged slots to a journal file together with a record that says which
 *     slots they are, and returns only after the transaction is durable. Decide how a replay can
 *     tell a complete transaction from a partly written one (a commit record written after a
 *     flush, or a checksum over the whole transaction).
 *   - The table is written later (checkpoint), when the journal is full. The journal may forget a
 *     transaction only after its slots are durable in the table.
 *   - jl_open replays the complete transactions it finds in the journal, in order.
 * tools/l1_check.sh counts the eMMC flush and FUA commands per commit: keep it at 2.3 or less.
 * The Week 13 lab, exercise 1-2, shows what an fsync on an appended file costs compared with
 * fdatasync on blocks that are already written.
 *
 * Helpers: ../common/crc32.h (crc32), pwrite_all and pread_all below.
 */
#define _GNU_SOURCE
#include "jlog.h"
#include "../common/crc32.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define BS 4096

struct jlog {
    int tfd;                      /* <dir>/table */
    int dfd;                      /* <dir> itself, for fsync of the directory */
    int open_tx;
    unsigned n;
    unsigned slot[JL_MAX_TX];
    /* TODO: the journal file, where the next transaction goes, the next transaction id,
     *       an in-memory copy of the table, which slots changed since the last checkpoint */
};

static int pwrite_all(int fd, const void *p, size_t n, off_t off)
{
    const char *c = p;
    while (n) {
        ssize_t w = pwrite(fd, c, n, off);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        c += w; n -= (size_t)w; off += w;
    }
    return 0;
}

static int pread_all(int fd, void *p, size_t n, off_t off)
{
    char *c = p;
    while (n) {
        ssize_t r = pread(fd, c, n, off);
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        if (r == 0) return -1;
        c += r; n -= (size_t)r; off += r;
    }
    return 0;
}

jlog *jl_open(const char *dir, size_t journal_kb)
{
    char p[512];
    struct stat st;
    jlog *j = calloc(1, sizeof *j);
    if (!j) return NULL;
    (void)journal_kb;             /* TODO: size of the journal file */
    j->dfd = open(dir, O_RDONLY | O_DIRECTORY);
    snprintf(p, sizeof p, "%s/table", dir);
    j->tfd = open(p, O_RDWR | O_CREAT, 0644);
    if (j->dfd < 0 || j->tfd < 0 || fstat(j->tfd, &st)) goto fail;
    if (st.st_size != (off_t)JL_SLOTS * BS) {         /* first use: a table of zeros */
        static const unsigned char z[BS];
        for (unsigned s = 0; s < JL_SLOTS; s++)
            if (pwrite_all(j->tfd, z, BS, (off_t)s * BS)) goto fail;
        if (fsync(j->tfd) || fsync(j->dfd)) goto fail;
    }
    /* TODO: open or create the journal, replay complete transactions, checkpoint */
    return j;
fail:
    jl_close(j);
    return NULL;
}

int jl_begin(jlog *j)
{
    if (j->open_tx) return -1;
    j->open_tx = 1;
    j->n = 0;
    return 0;
}

int jl_put(jlog *j, unsigned slot, const void *val)
{
    if (!j->open_tx || slot >= JL_SLOTS || j->n >= JL_MAX_TX) return -1;
    for (unsigned i = 0; i < j->n; i++)
        if (j->slot[i] == slot) return -1;
    j->slot[j->n++] = slot;
    /* TODO: stage the value instead of writing the table now */
    return pwrite_all(j->tfd, val, BS, (off_t)slot * BS);
}

int jl_commit(jlog *j)
{
    if (!j->open_tx) return -1;
    j->open_tx = 0;
    /* TODO: write the transaction to the journal and make it durable; checkpoint when full */
    return fdatasync(j->tfd);
}

int jl_get(jlog *j, unsigned slot, void *val)
{
    if (slot >= JL_SLOTS) return -1;
    /* TODO: return the latest committed value */
    return pread_all(j->tfd, val, BS, (off_t)slot * BS);
}

int jl_close(jlog *j)
{
    if (!j) return 0;
    if (j->tfd > 0) close(j->tfd);
    if (j->dfd > 0) close(j->dfd);
    free(j);
    return 0;
}
