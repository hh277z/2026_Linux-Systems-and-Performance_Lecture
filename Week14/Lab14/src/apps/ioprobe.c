/* ioprobe: the foreground app of exercise 3. Reads one random 4 KiB block of a file every
 * <interval_ms> with O_DIRECT (data not in the page cache) and reports the read latency.
 *
 *   ioprobe <file> <secs> [interval_ms]
 *
 * Output: reads=N mean_us p50_us p99_us max_us over_10ms (reads that took more than 10 ms)
 */
#include "common.h"
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: ioprobe <file> <secs> [interval_ms]\n");
        return 2;
    }
    double secs = atof(argv[2]), iv = argc > 3 ? atof(argv[3]) * 1000 : 10000;
    if (!(secs > 0 && iv > 0 && secs * 1e6 / iv < 100000000)) {
        return 2;
    }
    int fd = open(argv[1], O_RDONLY | O_DIRECT);
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) {
        perror(argv[1]);
        return 1;
    }
    long nblk = st.st_size / 4096;
    if (nblk < 1) {
        fprintf(stderr, "ioprobe: file too small\n");
        return 1;
    }
    void *buf;
    if (posix_memalign(&buf, 4096, 4096)) {
        return 1;
    }
    int cap = (int)(secs * 1e6 / iv) + 16, n = 0, over = 0;
    double *lat = calloc((size_t)cap, sizeof *lat), sum = 0, mx = 0;
    if (!lat) {
        free(buf);
        close(fd);
        return 1;
    }
    uint64_t seed = 0x9e3779b97f4a7c15ull ^ (uint64_t)getpid();
    double t0 = now_us(), next = t0;
    while (now_us() - t0 < secs * 1e6 && n < cap) {
        off_t off = (off_t)(rng_next(&seed) % (uint64_t)nblk) * 4096;
        double a = now_us();
        if (pread(fd, buf, 4096, off) != 4096) {
            perror("pread");
            return 1;
        }
        double d = now_us() - a; // KEY one read, as the app sees it
        lat[n++] = d;
        sum += d;
        if (d > mx) {
            mx = d;
        }
        if (d > 10000) {
            over++;
        }
        next += iv;
        sleep_us(next - now_us());
    }
    double mean = n ? sum / n : 0;
    double p99 = pct(lat, n, 99), p50 = pct(lat, n, 50);
    printf("reads=%d mean_us=%.0f p50_us=%.0f p99_us=%.0f max_us=%.0f over_10ms=%d\n",
           n,
           mean,
           p50,
           p99,
           mx,
           over);
    return 0;
}
