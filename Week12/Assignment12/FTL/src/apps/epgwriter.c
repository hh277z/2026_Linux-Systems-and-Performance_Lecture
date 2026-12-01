/*
 * epgwriter: what a TV writes while someone is watching (Assignment 12, Level 3).
 *
 *   epgwriter -d DIR [-r mb_per_s] [-s file_mb] [-k keep] [-t seconds] [-c counter_file]
 *
 * Downloads EPG pages and thumbnails as files of file_mb (default 2 MB) at
 * mb_per_s (default 2), each written and fdatasync'ed, and keeps only the
 * newest keep files (default 24): older ones are deleted. On a file system
 * without online discard the deleted blocks still look valid to the eMMC
 * until fstrim tells it otherwise (lecture p.29).
 * -c keeps the total MB deleted so far in counter_file (tvmaintd reads it, like
 * a service that knows how much its cache freed).
 * Prints MB written and deleted when it stops (after -t seconds or SIGTERM).
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t stop;
static void on_sig(int s) { (void)s; stop = 1; }

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
    const char *dir = NULL, *counter = NULL;
    double rate = 2, secs = 0;
    long file_mb = 2, keep = 24;
    int c;
    while ((c = getopt(argc, argv, "d:r:s:k:t:c:")) != -1) {
        switch (c) {
        case 'd': dir = optarg; break;
        case 'r': rate = atof(optarg); break;
        case 's': file_mb = atol(optarg); break;
        case 'k': keep = atol(optarg); break;
        case 't': secs = atof(optarg); break;
        case 'c': counter = optarg; break;
        default: goto usage;
        }
    }
    if (!dir || rate <= 0 || file_mb < 1 || keep < 1) goto usage;
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);
    size_t chunk = 256 * 1024;
    char *buf = malloc(chunk);
    for (size_t i = 0; i < chunk; i++) buf[i] = (char)(i * 131 + 7);
    unsigned long seq = 0, first = 0;
    char p[600];
    /* continue after the files a previous run left */
    for (unsigned long i = 0; i < 1000000; i++) {
        snprintf(p, sizeof p, "%s/epg_%06lu.dat", dir, i);
        if (access(p, F_OK) == 0) { if (seq == 0 && first == 0) first = i; seq = i + 1; }
        else if (seq) break;
    }
    double t0 = now_s(), written = 0, deleted = 0, base = 0;
    if (counter) { FILE *f = fopen(counter, "r"); if (f) { if (fscanf(f, "%lf", &base) != 1) base = 0; fclose(f); } }
    while (!stop && (secs <= 0 || now_s() - t0 < secs)) {
        snprintf(p, sizeof p, "%s/epg_%06lu.dat", dir, seq++);
        int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) { perror(p); return 1; }
        for (long done = 0; done < file_mb * 1024 * 1024 && !stop; done += (long)chunk) {
            buf[0] = (char)seq;
            if (write(fd, buf, chunk) != (ssize_t)chunk) { perror("write"); return 1; }
            written += chunk / 1048576.0;
            double ahead = written / rate - (now_s() - t0);       /* keep to the rate */
            if (ahead > 0) usleep((useconds_t)(ahead * 1e6));
        }
        fdatasync(fd);
        close(fd);
        while (seq - first > (unsigned long)keep) {
            snprintf(p, sizeof p, "%s/epg_%06lu.dat", dir, first++);
            if (unlink(p) == 0) deleted += (double)file_mb;
        }
        if (counter) { FILE *f = fopen(counter, "w"); if (f) { fprintf(f, "%.0f\n", base + deleted); fclose(f); } }
    }
    printf("epgwriter: wrote %.0f MB, deleted %.0f MB in %.1f s\n", written, deleted, now_s() - t0);
    return 0;
usage:
    fprintf(stderr, "usage: epgwriter -d DIR [-r mb_per_s] [-s file_mb] [-k keep] [-t seconds] [-c counter_file]\n");
    return 2;
}
