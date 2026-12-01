/*
 * ftlcheck: does the device give back what was written? (Assignment 12, Level 1)
 *
 *   ftlcheck -d /dev/nbd0 [-s size_mb] [-w write_mb] [-t threads] [-r trim_per_1000] [-S seed]
 *
 * 1. fill    every 4 KB unit once, in 1 MB writes
 * 2. random  4 KB overwrites at random units for write_mb in total; now and then
 *            a 64 KB TRIM (BLKDISCARD), and a read of a random unit to check it
 * 3. verify  read every unit back
 * Each thread owns one contiguous part of the device, so it always knows which
 * version every one of its units must hold. A unit holds 16-byte stamps
 * (magic, lpn, version) all over; a trimmed unit must read as zeros.
 * An erased unit reads as 0xFF in emmcsim: that is reported as "erased".
 *
 * Exit status: 0 = no error, 1 = data errors, 2 = I/O errors or usage.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/fs.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#ifdef HAVE_LIBNBD
#include <libnbd.h>
#endif

#define UNIT  4096u
#define MAGIC 0x4654434b45434b31ull     /* "FTCKECK1" */

static const char *dev;
static uint64_t units, write_units;
static int nthreads = 4, trim_permille = 5;
static uint64_t seed0 = 12;
static int nerr_print = 10;
static pthread_mutex_t out_mu = PTHREAD_MUTEX_INITIALIZER;

struct th {
    int id, fd;
#ifdef HAVE_LIBNBD
    struct nbd_handle *nbd;
#endif
    uint64_t lo, hi;                /* units [lo, hi) */
    uint32_t *ver;                  /* 0 = trimmed (zeros) */
    uint64_t rng;
    uint64_t writes, trims, reads, errors, erased, ioerr;
    uint8_t *buf;
};

static uint64_t rnd(struct th *t)
{
    t->rng ^= t->rng << 13; t->rng ^= t->rng >> 7; t->rng ^= t->rng << 17;
    return t->rng;
}

static int io(struct th *t, int wr, void *b, size_t len, uint64_t unit)
{
    off_t off = (off_t)(unit * UNIT);
#ifdef HAVE_LIBNBD
    if (t->nbd) {
        int rc = wr ? nbd_pwrite(t->nbd, b, len, (uint64_t)off, 0) : nbd_pread(t->nbd, b, len, (uint64_t)off, 0);
        return rc;
    }
#endif
    ssize_t n = wr ? pwrite(t->fd, b, len, off) : pread(t->fd, b, len, off);
    return n == (ssize_t)len ? 0 : -1;
}

static int trim(struct th *t, uint64_t unit, uint64_t n)
{
#ifdef HAVE_LIBNBD
    if (t->nbd) return nbd_trim(t->nbd, n * UNIT, unit * UNIT, 0);
#endif
    uint64_t r[2] = { unit * UNIT, n * UNIT };
    return ioctl(t->fd, BLKDISCARD, r);
}

static void stamp(uint8_t *p, uint64_t lpn, uint32_t v)
{
    if (!v) { memset(p, 0, UNIT); return; }
    uint64_t *q = (uint64_t *)p;
    for (unsigned i = 0; i < UNIT / 8; i += 2) { q[i] = MAGIC ^ lpn; q[i + 1] = ((uint64_t)v << 32) | (lpn & 0xffffffff); }
}

static void check(struct th *t, const uint8_t *p, uint64_t lpn)
{
    uint8_t want[UNIT];
    uint32_t v = t->ver[lpn - t->lo];
    t->reads++;
    stamp(want, lpn, v);
    if (!memcmp(p, want, UNIT)) return;
    t->errors++;
    int erased = 1;
    for (unsigned i = 0; i < UNIT; i++) if (p[i] != 0xFF) { erased = 0; break; }
    if (erased) t->erased++;
    pthread_mutex_lock(&out_mu);
    if (nerr_print > 0) {
        nerr_print--;
        const uint64_t *q = (const uint64_t *)p;
        if (erased)
            printf("ERROR unit %" PRIu64 " (byte %" PRIu64 "): expected version %u, read erased NAND (0xFF): data lost\n",
                   lpn, lpn * UNIT, v);
        else if ((uint64_t)(q[0] ^ MAGIC) < units)
            printf("ERROR unit %" PRIu64 ": expected version %u, read unit %" PRIu64 " version %u\n",
                   lpn, v, (uint64_t)(q[0] ^ MAGIC), (unsigned)(q[1] >> 32));
        else
            printf("ERROR unit %" PRIu64 ": expected version %u, read something else (first bytes %016" PRIx64 ")\n",
                   lpn, v, q[0]);
    }
    pthread_mutex_unlock(&out_mu);
}

static void *run(void *arg)
{
    struct th *t = arg;
    uint64_t n = t->hi - t->lo;
    /* 1. fill */
    for (uint64_t u = t->lo; u < t->hi; u += 256) {
        uint64_t k = t->hi - u < 256 ? t->hi - u : 256;
        for (uint64_t i = 0; i < k; i++) { t->ver[u + i - t->lo] = 1; stamp(t->buf + i * UNIT, u + i, 1); }
        if (io(t, 1, t->buf, k * UNIT, u)) { t->ioerr++; return NULL; }
        t->writes += k;
    }
    /* 2. random overwrites, trims, spot checks */
    uint64_t todo = write_units / (uint64_t)nthreads;
    for (uint64_t w = 0; w < todo; w++) {
        uint64_t u = t->lo + rnd(t) % n;
        uint64_t r = rnd(t) % 1000;
        if (r < (uint64_t)trim_permille && t->hi - u >= 16) {
            if (trim(t, u, 16)) { t->ioerr++; return NULL; }
            for (int i = 0; i < 16; i++) t->ver[u + i - t->lo] = 0;
            t->trims++;
            continue;
        }
        if (r >= 990) {                         /* about 1% of the steps: read and check */
            if (io(t, 0, t->buf, UNIT, u)) { t->ioerr++; return NULL; }
            check(t, t->buf, u);
            continue;
        }
        uint32_t v = t->ver[u - t->lo] + 1;
        if (v < 2) v = 2;
        t->ver[u - t->lo] = v;
        stamp(t->buf, u, v);
        if (io(t, 1, t->buf, UNIT, u)) { t->ioerr++; return NULL; }
        t->writes++;
    }
    /* 3. read everything back */
    for (uint64_t u = t->lo; u < t->hi; u += 256) {
        uint64_t k = t->hi - u < 256 ? t->hi - u : 256;
        if (io(t, 0, t->buf, k * UNIT, u)) { t->ioerr++; return NULL; }
        for (uint64_t i = 0; i < k; i++) check(t, t->buf + i * UNIT, u + i);
    }
    return NULL;
}

int main(int argc, char **argv)
{
    uint64_t size_mb = 0, write_mb = 0;
    int c;
    while ((c = getopt(argc, argv, "d:s:w:t:r:S:")) != -1) {
        switch (c) {
        case 'd': dev = optarg; break;
        case 's': size_mb = strtoull(optarg, NULL, 0); break;
        case 'w': write_mb = strtoull(optarg, NULL, 0); break;
        case 't': nthreads = atoi(optarg); break;
        case 'r': trim_permille = atoi(optarg); break;
        case 'S': seed0 = strtoull(optarg, NULL, 0); break;
        default: goto usage;
        }
    }
    if (!dev || nthreads < 1 || nthreads > 64) goto usage;

    struct th *T = calloc((size_t)nthreads, sizeof *T);
    int is_nbd = strncmp(dev, "nbd", 3) == 0;
    for (int i = 0; i < nthreads; i++) {
        T[i].id = i;
        T[i].fd = -1;
        if (is_nbd) {
#ifdef HAVE_LIBNBD
            T[i].nbd = nbd_create();
            if (!T[i].nbd || nbd_connect_uri(T[i].nbd, dev)) { fprintf(stderr, "ftlcheck: %s\n", nbd_get_error()); return 2; }
            if (!size_mb) size_mb = (uint64_t)nbd_get_size(T[i].nbd) >> 20;
#else
            fprintf(stderr, "ftlcheck: built without libnbd, give a block device\n");
            return 2;
#endif
        } else {
            T[i].fd = open(dev, O_RDWR | O_DIRECT);
            if (T[i].fd < 0) { fprintf(stderr, "ftlcheck: %s: %s\n", dev, strerror(errno)); return 2; }
            if (!size_mb) {
                uint64_t bytes = 0;
                if (ioctl(T[i].fd, BLKGETSIZE64, &bytes) == 0) size_mb = bytes >> 20;
            }
        }
    }
    if (!size_mb) goto usage;
    units = size_mb * 1024 * 1024 / UNIT;
    write_units = (write_mb ? write_mb : 2 * size_mb) * 1024 * 1024 / UNIT;
    printf("ftlcheck: %s, %" PRIu64 " MB, fill once, then %" PRIu64 " MB of random 4 KB writes, %d threads, trim %d/1000\n",
           dev, size_mb, write_units * UNIT >> 20, nthreads, trim_permille);
    fflush(stdout);

    pthread_t pt[64];
    for (int i = 0; i < nthreads; i++) {
        T[i].lo = units * (uint64_t)i / (uint64_t)nthreads;
        T[i].hi = units * (uint64_t)(i + 1) / (uint64_t)nthreads;
        T[i].ver = calloc(T[i].hi - T[i].lo, sizeof *T[i].ver);
        T[i].rng = seed0 * 0x9E3779B97F4A7C15ull + (uint64_t)i * 7919 + 1;
        if (posix_memalign((void **)&T[i].buf, 4096, 256 * UNIT)) return 2;
        pthread_create(&pt[i], NULL, run, &T[i]);
    }
    uint64_t w = 0, tr = 0, rd = 0, er = 0, erased = 0, ioe = 0;
    for (int i = 0; i < nthreads; i++) {
        pthread_join(pt[i], NULL);
        w += T[i].writes; tr += T[i].trims; rd += T[i].reads; er += T[i].errors; erased += T[i].erased; ioe += T[i].ioerr;
    }
    printf("ftlcheck: %" PRIu64 " unit writes, %" PRIu64 " trims, %" PRIu64 " units checked, %" PRIu64 " wrong (%" PRIu64 " erased), %" PRIu64 " I/O errors\n",
           w, tr, rd, er, erased, ioe);
    printf("ftlcheck: %s\n", ioe ? "I/O ERROR" : er ? "DATA ERROR" : "OK");
    return ioe ? 2 : er ? 1 : 0;
usage:
    fprintf(stderr, "usage: ftlcheck -d /dev/nbd0 [-s size_mb] [-w write_mb] [-t threads] [-r trim_per_1000] [-S seed]\n");
    return 2;
}
