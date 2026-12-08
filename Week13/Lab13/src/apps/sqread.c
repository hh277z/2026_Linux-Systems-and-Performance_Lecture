/* sqread: random 4 KiB reads over every file under a directory, like an app launch on a cold cache.
 *
 *   sqread <dir> <reads> [seed]
 *
 * Files are picked in proportion to their size, offsets are 4 KiB aligned. After the reads,
 * mincore() counts the pages of these files now in the page cache: on SquashFS a read fills
 * every page of the decompressed block, so resident bytes / requested bytes is the
 * decompression amplification.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAXF 4096
static char *name[MAXF];
static off_t size[MAXF];
static int nf;

static void scan(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) { perror(dir); exit(1); }
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char p[1024];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        struct stat sb;
        if (lstat(p, &sb)) continue;
        if (S_ISDIR(sb.st_mode)) scan(p);
        else if (S_ISREG(sb.st_mode) && sb.st_size >= 4096 && nf < MAXF) { name[nf] = strdup(p); size[nf++] = sb.st_size; }
    }
    closedir(d);
}

static int cmp(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static uint64_t rng = 88172645463325252ull;
static uint64_t next(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: sqread <dir> <reads> [seed]\n"); return 2; }
    int n = atoi(argv[2]);
    if (argc > 3) rng ^= strtoull(argv[3], NULL, 10) * 0x9E3779B97F4A7C15ull;
    scan(argv[1]);
    if (!nf) { fprintf(stderr, "no files\n"); return 1; }
    off_t total = 0;
    for (int i = 0; i < nf; i++) total += size[i];
    int *fd = calloc(nf, sizeof *fd);
    for (int i = 0; i < nf; i++) {
        fd[i] = open(name[i], O_RDONLY);
        posix_fadvise(fd[i], 0, 0, POSIX_FADV_RANDOM);       /* no file readahead: only the FS block is read */
    }
    double *lat = malloc(n * sizeof *lat);
    char buf[4096];
    for (int k = 0; k < n; k++) {
        off_t pick = (off_t)(next() % (uint64_t)total), acc = 0;
        int i = 0;
        while (i < nf - 1 && acc + size[i] <= pick) acc += size[i++];
        off_t off = (off_t)(next() % (uint64_t)(size[i] / 4096)) * 4096;
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        if (pread(fd[i], buf, sizeof buf, off) != (ssize_t)sizeof buf) { perror(name[i]); return 1; }
        clock_gettime(CLOCK_MONOTONIC, &b);
        lat[k] = (b.tv_sec - a.tv_sec) * 1e6 + (b.tv_nsec - a.tv_nsec) / 1e3;
    }
    double sum = 0;
    for (int k = 0; k < n; k++) sum += lat[k];
    qsort(lat, n, sizeof *lat, cmp);
    uint64_t resident = 0;
    long pg = sysconf(_SC_PAGESIZE);
    for (int i = 0; i < nf; i++) {
        size_t len = (size[i] + pg - 1) / pg;
        void *m = mmap(NULL, size[i], PROT_READ, MAP_SHARED, fd[i], 0);
        unsigned char *v = malloc(len);
        if (m != MAP_FAILED && mincore(m, size[i], v) == 0)
            for (size_t j = 0; j < len; j++) resident += v[j] & 1;
        if (m != MAP_FAILED) munmap(m, size[i]);
        free(v);
    }
    printf("files=%d file_bytes=%lld reads=%d requested_bytes=%lld resident_bytes=%llu "
           "lat_mean_us=%.1f lat_p50_us=%.1f lat_p99_us=%.1f\n",
           nf, (long long)total, n, (long long)n * 4096, (unsigned long long)resident * pg,
           sum / n, lat[n / 2], lat[(int)(n * 0.99)]);
    return 0;
}
