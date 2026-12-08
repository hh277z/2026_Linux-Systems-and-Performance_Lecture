/* replay: Level 3. Replay a launch trace over the mounted images with a cold page cache.
 *
 *   replay <map file> <trace file>
 *
 * map file: one line per file in the images:  <name in trace> <path under a mount> <compressor>
 * trace:    <name> <offset> <length> per line ('#' starts a comment)
 *
 * Readahead is turned off (POSIX_FADV_RANDOM) so every read pulls in only the file system block
 * it needs. After the trace, mincore counts the page cache bytes of every file that was read,
 * per compressor: those bytes were decompressed (or copied, for uncompressed blocks).
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAXF 4096
static char *tname[MAXF], *path[MAXF], *comp[MAXF];
static int fds[MAXF];
static int nf;

static int find(const char *n)
{
    for (int i = 0; i < nf; i++)
        if (!strcmp(tname[i], n)) return i;
    return -1;
}

static double now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: replay <map file> <trace file>\n"); return 2; }
    FILE *m = fopen(argv[1], "r"), *t = fopen(argv[2], "r");
    if (!m || !t) { perror("replay"); return 1; }
    char a[1024], b[1024], c[64], line[2048];
    while (nf < MAXF && fscanf(m, "%1023s %1023s %63s", a, b, c) == 3) {
        tname[nf] = strdup(a); path[nf] = strdup(b); comp[nf] = strdup(c); fds[nf] = -1; nf++;
    }
    fclose(m);
    char *buf = aligned_alloc(4096, 1 << 20);
    long reads = 0, missing = 0;
    double req = 0, tsum = 0;
    while (fgets(line, sizeof line, t)) {
        long long off, len;
        if (line[0] == '#' || sscanf(line, "%1023s %lld %lld", a, &off, &len) != 3) continue;
        int i = find(a);
        if (i < 0) { missing++; continue; }
        if (fds[i] < 0) {
            fds[i] = open(path[i], O_RDONLY);
            if (fds[i] < 0) { missing++; continue; }
            posix_fadvise(fds[i], 0, 0, POSIX_FADV_RANDOM);
        }
        if (len > 1 << 20) len = 1 << 20;
        double t0 = now_us();
        ssize_t r = pread(fds[i], buf, (size_t)len, off);
        tsum += now_us() - t0;
        if (r != len) { missing++; continue; }
        reads++;
        req += (double)len;
    }
    fclose(t);
    /* page cache bytes per compressor */
    const char *names[8];
    double res[8] = {0};
    int nc = 0;
    long pg = sysconf(_SC_PAGESIZE);
    for (int i = 0; i < nf; i++) {
        if (fds[i] < 0) continue;
        struct stat st;
        if (fstat(fds[i], &st) || st.st_size == 0) continue;
        void *p = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fds[i], 0);
        if (p == MAP_FAILED) continue;
        size_t np = ((size_t)st.st_size + (size_t)pg - 1) / (size_t)pg;
        unsigned char *v = malloc(np);
        double r = 0;
        if (!mincore(p, (size_t)st.st_size, v))
            for (size_t k = 0; k < np; k++) r += (v[k] & 1) ? (double)pg : 0;
        free(v);
        munmap(p, (size_t)st.st_size);
        int k;
        for (k = 0; k < nc && strcmp(names[k], comp[i]); k++) ;
        if (k == nc && nc < 8) names[nc++] = comp[i];
        if (k < 8) res[k] += r;
    }
    printf("reads=%ld\nmissing=%ld\nrequested_bytes=%.0f\nread_us_total=%.0f\n", reads, missing, req, tsum);
    for (int k = 0; k < nc; k++) printf("cache_%s=%.0f\n", names[k], res[k]);
    return missing ? 1 : 0;
}
