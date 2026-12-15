/*
 * uiobench: random reads and writes through src/apps/uio.c, for Level 1 measurements.
 *
 *   uiobench <file> <engine> <qd> <secs> [bs_kb] [direct] [read|write]
 *     engine  uio          io_uring (or the thread pool if io_uring cannot be used)
 *             uio-threads  UIO_THREADS
 *             uio-fixed    UIO_FIXED_BUFS
 *             uio-sqpoll   UIO_SQPOLL
 *             psync        pread in a loop, one request at a time (qd is ignored)
 *     direct  1: open with O_DIRECT (requests go to the device), 0: page cache (default)
 *     write   random writes into the file instead of reads (no fsync)
 *
 * Keeps qd requests in flight: after each uio_wait, a new read is queued for every completion
 * and the batch is submitted with one uio_submit. Prints one line of key=value.
 * cpu_us_per_io uses getrusage(RUSAGE_SELF), not system-wide CPU time.
 * lat_mean_us and lat_p99_us use up to the first 2^22 completed operations.
 */
#define _GNU_SOURCE
#include "uio.h"
#include "common.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

static double cpu_us(void)
{
    struct rusage r;
    getrusage(RUSAGE_SELF, &r);
    return (r.ru_utime.tv_sec + r.ru_stime.tv_sec) * 1e6 + r.ru_utime.tv_usec + r.ru_stime.tv_usec;
}

int main(int argc, char **argv)
{
    if (argc < 5) {
        fprintf(stderr,
                "usage: uiobench <file> <engine> <qd> <secs> [bs_kb] [direct] [read|write]\n");
        return 2;
    }
    const char *path = argv[1], *eng = argv[2];
    int qd = atoi(argv[3]);
    double secs = atof(argv[4]);
    size_t bs = (size_t)(argc > 5 ? atoi(argv[5]) : 4) * 1024;
    int direct = argc > 6 && atoi(argv[6]);
    int wr = argc > 7 && !strcmp(argv[7], "write");
    if (!(secs > 0) || bs == 0 || bs > (1u << 30) || (argc > 7 && !wr && strcmp(argv[7], "read"))) {
        return 2;
    }
    if (qd < 1 || qd > 256) {
        fprintf(stderr, "uiobench: qd 1..256\n");
        return 2;
    }
    int fd = open(path, (wr ? O_RDWR : O_RDONLY) | (direct ? O_DIRECT : 0));
    if (fd < 0) {
        perror(path);
        return 1;
    }
    struct stat sb;
    if (fstat(fd, &sb)) {
        perror("fstat");
        return 1;
    }
    uint64_t nblk = (uint64_t)sb.st_size / bs;
    if (nblk < 1) {
        fprintf(stderr, "uiobench: file too small\n");
        return 1;
    }
    uint64_t rng = 0x5eed;
    int maxlat = 1 << 22;
    double *lat = malloc(sizeof(double) * (size_t)maxlat);
    if (!lat) {
        return 1;
    }
    long nlat = 0, ios = 0, errs = 0;
    const char *mode = "psync";
    double c0, t0, t1, c1;

    if (!strcmp(eng, "psync")) {
        char *b;
        if (posix_memalign((void **)&b, 4096, bs)) {
            return 1;
        }
        if (wr) {
            memset(b, 0x5a, bs);
        }
        qd = 1;
        c0 = cpu_us();
        t0 = now_us();
        double end = t0 + secs * 1e6;
        while (now_us() < end) {
            double s = now_us();
            off_t off = (off_t)((rng_next(&rng) % nblk) * bs);
            if ((wr ? pwrite(fd, b, bs, off) : pread(fd, b, bs, off)) != (ssize_t)bs) {
                errs++;
            }
            if (nlat < maxlat) {
                lat[nlat++] = now_us() - s;
            }
            ios++;
        }
        t1 = now_us();
        c1 = cpu_us();
        free(b);
    } else {
        int fl = !strcmp(eng, "uio-threads")  ? UIO_THREADS
                 : !strcmp(eng, "uio-fixed")  ? UIO_FIXED_BUFS
                 : !strcmp(eng, "uio-sqpoll") ? UIO_SQPOLL
                                              : 0;
        if (strcmp(eng, "uio") && !fl) {
            fprintf(stderr, "uiobench: unknown engine %s\n", eng);
            return 2;
        }
        struct uio_opt o = {(unsigned)qd, (unsigned)qd, bs, fl};
        struct uio *u = uio_open(&o);
        if (!u) {
            fprintf(stderr, "uiobench: uio_open: %s\n", strerror(errno));
            return 1;
        }
        mode = uio_mode(u) == UIO_MODE_URING     ? "uring"
               : uio_mode(u) == UIO_MODE_THREADS ? "threads"
                                                 : "skeleton";
        double *start = calloc((size_t)qd, sizeof *start);
        struct uio_cqe *c = calloc((size_t)qd, sizeof *c);
        if (!start || !c) {
            return 1;
        }
        for (int i = 0; i < qd; ++i) {
            void *buf = uio_buf(u, (unsigned)i);
            if (!buf) {
                fprintf(stderr, "uiobench: missing buffer\n");
                return 1;
            }
            if (wr) {
                memset(buf, 0x5a, bs);
            }
        }
        /* tag는 버퍼 번호다. 완료된 슬롯만 다시 채워 QD를 유지한다. */
        c0 = cpu_us();
        t0 = now_us();
        double end = t0 + secs * 1e6;
        for (int i = 0; i < qd; i++) {
            start[i] = now_us();
            off_t off = (off_t)((rng_next(&rng) % nblk) * bs);
            if (wr) {
                uio_write(u, fd, uio_buf(u, (unsigned)i), bs, off, (uint64_t)i);
            } else {
                uio_read(u, fd, uio_buf(u, (unsigned)i), bs, off, (uint64_t)i);
            }
        }
        if (uio_submit(u) != qd) {
            fprintf(stderr, "uiobench: initial submit failed\n");
            return 1;
        }
        int live = qd;
        while (live > 0) {
            int n = uio_wait(u, c, 1, qd);
            if (n < 0) {
                fprintf(stderr, "uiobench: uio_wait: %s\n", strerror(-n));
                return 1;
            }
            if (!n || n > live) {
                fprintf(stderr, "uiobench: invalid completion count\n");
                return 1;
            }
            double now = now_us();
            int q = 0;
            for (int k = 0; k < n; k++) {
                if (c[k].tag >= (uint64_t)qd) {
                    fprintf(stderr, "uiobench: invalid tag\n");
                    return 1;
                }
                int i = (int)c[k].tag;
                if (c[k].res != (int64_t)bs) {
                    errs++;
                }
                if (nlat < maxlat) {
                    lat[nlat++] = now - start[i];
                }
                ios++;
                if (now < end) {
                    start[i] = now;
                    off_t off = (off_t)((rng_next(&rng) % nblk) * bs);
                    if (wr) {
                        uio_write(u, fd, uio_buf(u, (unsigned)i), bs, off, (uint64_t)i);
                    } else {
                        uio_read(u, fd, uio_buf(u, (unsigned)i), bs, off, (uint64_t)i);
                    }
                    q++;
                } else {
                    live--;
                }
            }
            if (q && uio_submit(u) != q) {
                fprintf(stderr, "uiobench: submit failed\n");
                return 1;
            }
        }
        t1 = now_us();
        c1 = cpu_us();
        uio_close(u);
        free(c);
        free(start);
    }
    close(fd);
    double el = (t1 - t0) / 1e6;
    double mean = 0;
    for (long i = 0; i < nlat; i++) {
        mean += lat[i];
    }
    mean = nlat ? mean / nlat : 0;
    printf("engine=%s mode=%s rw=%s qd=%d bs_kb=%zu direct=%d ios=%ld errors=%ld secs=%.2f "
           "iops=%.0f lat_mean_us=%.1f lat_p99_us=%.1f cpu_us_per_io=%.3f\n",
           eng,
           mode,
           wr ? "write" : "read",
           qd,
           bs / 1024,
           direct,
           ios,
           errs,
           el,
           ios / el,
           mean,
           pct(lat, (int)nlat, 99),
           ios ? (c1 - c0) / ios : 0);
    free(lat);
    return errs ? 1 : 0;
}
