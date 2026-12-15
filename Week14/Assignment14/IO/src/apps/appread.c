/*
 * appread: the app of Level 3. Every period_ms it reads all files in <dir> (its libraries
 * and resources) with 64 KiB preads through the page cache, and times each pass.
 *
 *   appread <dir> <period_ms>
 *     SIGUSR1   start counting (passes before it are not counted)
 *     SIGUSR2   stop counting
 *     SIGTERM   print the result and exit
 *   Output: files mib passes base_pass_ms pass_p50_ms pass_p99_ms pass_max_ms slow_passes read_p99_us
 *     slow_passes: passes slower than 2 x the median before SIGUSR1, excluding the first two scans
 */
#define _GNU_SOURCE
#include "common.h"
#include <dirent.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t counting, stop;
static void on_sig(int s)
{
    if (s == SIGUSR1) {
        counting = 1;
    } else if (s == SIGUSR2) {
        counting = 2;
    } else {
        stop = 1;
    }
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: appread <dir> <period_ms>\n");
        return 2;
    }
    double period = atof(argv[2]) * 1000;
    signal(SIGUSR1, on_sig);
    signal(SIGUSR2, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);
    DIR *dp = opendir(argv[1]);
    if (!dp) {
        perror(argv[1]);
        return 1;
    }
    int fds[1024], nf = 0;
    long long total = 0;
    struct dirent *e;
    char path[4096];
    while ((e = readdir(dp)) && nf < 1024) {
        if (e->d_name[0] == '.') {
            continue;
        }
        snprintf(path, sizeof path, "%s/%s", argv[1], e->d_name);
        int fd = open(path, O_RDONLY);
        if (fd < 0) {
            continue;
        }
        total += lseek(fd, 0, SEEK_END);
        fds[nf++] = fd;
    }
    closedir(dp);
    if (!nf || total <= 0 || !(period > 0)) {
        return 1;
    }
    char *b = malloc(65536);
    int maxp = 100000;
    double *pass = malloc(sizeof(double) * (size_t)maxp),
           *before = malloc(sizeof(double) * (size_t)maxp);
    long maxr = 4000000, nr = 0;
    double *rl = malloc(sizeof(double) * (size_t)maxr);
    if (!b || !pass || !before || !rl) {
        perror("appread: allocate sample buffers");
        return 1;
    }
    int np = 0, nb = 0;
    double next = now_us();
    while (!stop) {
        /* 한 바퀴를 시작하고 끝낼 때의 측정 구간이 같아야 표본에 포함한다. */
        int phase = counting;
        double s = now_us();
        for (int i = 0; i < nf; i++) {
            for (off_t o = 0;; o += 65536) {
                double r0 = now_us();
                ssize_t k;
                do {
                    k = pread(fds[i], b, 65536, o);
                } while (k < 0 && errno == EINTR);
                if (k < 0) {
                    perror("appread: pread");
                    return 1;
                }
                if (k && counting == 1 && nr < maxr) {
                    rl[nr++] = now_us() - r0;
                }
                if (k < 65536) {
                    break;
                }
            }
        }
        double t = (now_us() - s) / 1000;
        if (phase == 1 && counting == 1) {
            if (np < maxp) {
                pass[np++] = t;
            }
        } else if (phase == 0 && counting == 0 && nb < maxp) {
            before[nb++] = t;
        }
        next += period;
        double now = now_us();
        if (next > now) {
            sleep_us(next - now);
        } else {
            next = now;
        }
    }
    double base = nb > 2 ? pct(before + 2, nb - 2, 50) : 0; /* the first passes fill the cache */
    int slow = 0;
    for (int i = 0; i < np; i++) {
        if (base > 0 && pass[i] > 2 * base) {
            slow++;
        }
    }
    double mx = 0;
    for (int i = 0; i < np; i++) {
        if (pass[i] > mx) {
            mx = pass[i];
        }
    }
    double p50 = pct(pass, np, 50), p99 = pct(pass, np, 99);
    printf("files=%d mib=%.1f passes=%d base_pass_ms=%.2f pass_p50_ms=%.2f pass_p99_ms=%.2f "
           "pass_max_ms=%.2f slow_passes=%d read_p99_us=%.1f\n",
           nf,
           total / 1048576.0,
           np,
           base,
           p50,
           p99,
           mx,
           slow,
           pct(rl, (int)nr, 99));
    return 0;
}
