/*
 * dlsave: the downloader of Level 3. Receives <bytes> from a simulated network and stores
 * them with src/apps/dlstore.c.
 *
 *   dlsave <path> <bytes> <buffered|window|direct> [net_mbps] [chunk_kb] [seed]
 *       chunks of chunk_kb (default 64) arrive at net_mbps (default 32 MB/s); dl_write is
 *       called for each. Prints one line of key=value:
 *         rc            first error from dl_open, dl_write or dl_finish (0 = success)
 *         cpu_ms        process CPU from the network start through dl_finish
 *         mbps          bytes / time from the simulated network start to the return of dl_finish
 *         write_p99_us, write_max_us   time of one dl_write call
 *         lag_max_ms    how far the downloader fell behind the network (data waiting in the socket)
 *         finish_ms     time of dl_finish
 *   dlsave check <path> <bytes> [seed]
 *       compares the file with the stream that dlsave sends: check=ok | check=differs (first bad offset)
 */
#define _GNU_SOURCE
#include "dlstore.h"
#include "common.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

/* the byte stream: 8-byte words from splitmix64 of the word index */
static void gen(uint64_t seed, uint64_t off, char *b, size_t n)
{
    for (size_t i = 0; i < n;) {
        uint64_t o = off + i, w = o / 8;
        uint64_t z = seed + (w + 1) * 0x9E3779B97F4A7C15ull;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        z ^= z >> 31;
        size_t k = 8 - o % 8;
        if (k > n - i) {
            k = n - i;
        }
        memcpy(b + i, (char *)&z + o % 8, k);
        i += k;
    }
}

static int check(const char *path, uint64_t bytes, uint64_t seed)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        printf("check=missing error=%s\n", strerror(errno));
        return 1;
    }
    size_t n = 1 << 20;
    char *a = malloc(n), *b = malloc(n);
    uint64_t off = 0;
    while (off < bytes) {
        size_t want = bytes - off < n ? (size_t)(bytes - off) : n;
        ssize_t k = pread(fd, a, want, (off_t)off);
        if (k <= 0) {
            printf("check=short size=%lu expected=%lu\n", (unsigned long)off, (unsigned long)bytes);
            return 1;
        }
        gen(seed, off, b, (size_t)k);
        if (memcmp(a, b, (size_t)k)) {
            size_t i = 0;
            while (a[i] == b[i]) {
                i++;
            }
            printf("check=differs first_bad_offset=%lu\n", (unsigned long)(off + i));
            return 1;
        }
        off += (uint64_t)k;
    }
    char extra;
    if (pread(fd, &extra, 1, (off_t)bytes) == 1) {
        printf("check=differs reason=file_longer_than_%lu\n", (unsigned long)bytes);
        return 1;
    }
    printf("check=ok bytes=%lu\n", (unsigned long)bytes);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 4 && !strcmp(argv[1], "check")) {
        return check(
            argv[2], strtoull(argv[3], NULL, 0), argc > 4 ? strtoull(argv[4], NULL, 0) : 1);
    }
    if (argc < 4) {
        fprintf(
            stderr,
            "usage: dlsave <path> <bytes> <buffered|window|direct> [net_mbps] [chunk_kb] [seed]\n"
            "       dlsave check <path> <bytes> [seed]\n");
        return 2;
    }
    const char *path = argv[1];
    uint64_t bytes = strtoull(argv[2], NULL, 0);
    int mode = !strcmp(argv[3], "buffered") ? DL_BUFFERED
               : !strcmp(argv[3], "window") ? DL_WINDOW
               : !strcmp(argv[3], "direct") ? DL_DIRECT
                                            : -1;
    if (mode < 0) {
        fprintf(stderr, "dlsave: mode buffered, window or direct\n");
        return 2;
    }
    double mbps = argc > 4 ? atof(argv[4]) : 32;
    size_t chunk = (size_t)(argc > 5 ? atoi(argv[5]) : 64) * 1024;
    uint64_t seed = argc > 6 ? strtoull(argv[6], NULL, 0) : 1;

    if (!bytes || !(mbps > 0) || chunk == 0 || chunk > (1u << 30)) {
        fprintf(stderr, "dlsave: bytes, MB/s and chunk_kb must be positive (chunk <= 1 GiB)\n");
        return 2;
    }
    struct dl *d = dl_open(path, bytes, mode);
    if (!d) {
        printf("rc=%d error=dl_open:%s\n", -errno, strerror(errno));
        return 1;
    }
    char *b = malloc(chunk);
    long nch = (long)((bytes + chunk - 1) / chunk), nl = 0;
    double *lat = malloc(sizeof(double) * (size_t)nch);
    if (!lat || !b) {
        dl_close(d);
        free(b);
        free(lat);
        return 1;
    }
    clock_t cpu_start = clock();
    double t0 = now_us(), lag_max = 0, wmax = 0;
    int rc = 0;
    for (uint64_t off = 0; off < bytes; off += chunk) {
        size_t n = bytes - off < chunk ? (size_t)(bytes - off) : chunk;
        double due = t0 + (off + n) / mbps; /* when the network has delivered this chunk */
        double now = now_us();
        if (now < due) {
            sleep_us(due - now);
        }
        /* wakeup 지연도 포함해 이번 청크를 받기 시작한 시점의 누적 지연을 잰다. */
        double late = now_us() - due;
        if (late > lag_max) {
            lag_max = late;
        }
        gen(seed, off, b, n);
        double s = now_us();
        rc = dl_write(d, b, n);
        double w = now_us() - s;
        lat[nl++] = w;
        if (w > wmax) {
            wmax = w;
        }
        if (rc) {
            break;
        }
    }
    double tf = now_us();
    if (!rc) {
        rc = dl_finish(d);
    }
    double t1 = now_us();
    double cpu_ms = 1000.0 * (clock() - cpu_start) / CLOCKS_PER_SEC;
    dl_close(d);
    printf("mode=%s rc=%d bytes=%lu mbps=%.1f net_mbps=%.1f write_p99_us=%.0f write_max_us=%.0f "
           "lag_max_ms=%.1f finish_ms=%.1f cpu_ms=%.2f\n",
           argv[3],
           rc,
           (unsigned long)bytes,
           rc ? 0.0 : bytes / (t1 - t0),
           mbps,
           pct(lat, (int)nl, 99),
           wmax,
           lag_max / 1e3,
           (t1 - tf) / 1e3,
           cpu_ms);
    free(b);
    free(lat);
    return rc ? 1 : 0;
}
