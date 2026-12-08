/* savetest: save settings.json again and again with one of three patterns, until the power is cut.
 *
 *   savetest save  <inplace|rename|nodirsync|safe> <dir> <interval_ms> <status file> [count]
 *   savetest check <dir> <status file>
 *
 *   inplace    open(O_TRUNC), write, close
 *   rename     write tmp, close, rename(tmp, settings.json)
 *   nodirsync  write tmp, fsync(tmp), close, rename
 *   safe       write tmp, fsync(tmp), close, rename, fsync(dir)
 *
 * With a count, save stops after that many saves and prints the time per save.
 *
 * Each save writes a new version of <dir>/settings.json (SIZE bytes, version on the first line,
 * a checksum on the last line). After save() returns, the version is written to the status
 * file, which lives outside the eMMC (/tmp). check classifies what survived the power cut:
 *   new      the last version save() returned (or the one being saved at the cut)
 *   old      an older complete version
 *   empty    the file exists but has no bytes
 *   missing  no settings.json at all
 *   corrupt  bytes are there but the checksum does not match (partial or mixed blocks)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SIZE 6144                       /* two 4 KiB blocks: a partial write is visible */

static uint32_t crc(const char *p, size_t n)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) { h ^= (unsigned char)p[i]; h *= 16777619u; }
    return h;
}

static void fill(char *buf, unsigned ver)
{
    int n = snprintf(buf, SIZE, "{\"version\": %u,\n", ver);
    while (n < SIZE - 64)
        n += snprintf(buf + n, SIZE - n, "  \"picture_mode_%05d\": \"standard-%u\",\n", n, ver);
    memset(buf + n, ' ', SIZE - 32 - n);
    snprintf(buf + SIZE - 32, 32, "\"crc\": \"%08x\"}\n", crc(buf, SIZE - 32));
    buf[SIZE - 1] = '\n';
}

static int write_all(int fd, const char *p, size_t n)
{
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        p += w; n -= (size_t)w;
    }
    return 0;
}

static int save(const char *mode, const char *dir, const char *buf)
{
    char path[512], tmp[512];
    snprintf(path, sizeof path, "%s/settings.json", dir);
    snprintf(tmp, sizeof tmp, "%s/settings.json.tmp", dir);
    if (!strcmp(mode, "inplace")) {                       /* truncate, rewrite in place */
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0 || write_all(fd, buf, SIZE)) return -1;
        return close(fd);
    }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || write_all(fd, buf, SIZE)) return -1;
    int sync_data = !strcmp(mode, "safe") || !strcmp(mode, "nodirsync");
    if (sync_data && fsync(fd)) return -1;                 /* 2. data durable */
    if (close(fd)) return -1;
    if (rename(tmp, path)) return -1;                      /* 3. atomic switch */
    if (!strcmp(mode, "safe")) {                           /* 4. the new name durable */
        int d = open(dir, O_RDONLY | O_DIRECTORY);
        if (d < 0 || fsync(d)) return -1;
        close(d);
    }
    return 0;
}

static double now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

static int cmp_d(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static int do_save(int argc, char **argv)
{
    if (argc < 6) return 2;
    const char *mode = argv[2], *dir = argv[3], *status = argv[5];
    if (strcmp(mode, "inplace") && strcmp(mode, "rename") && strcmp(mode, "nodirsync") && strcmp(mode, "safe"))
        return 2;
    long ms = atol(argv[4]);
    unsigned count = argc > 6 ? (unsigned)atoi(argv[6]) : 0;
    double *lat = count ? calloc(count, sizeof *lat) : NULL;
    static char buf[SIZE];
    FILE *st = fopen(status, "w");
    if (!st) { perror(status); return 1; }
    fill(buf, 0);                                   /* version 0: saved safely and synced first */
    if (save("safe", dir, buf)) { perror("initial save"); return 1; }
    sync();
    for (unsigned v = 1; !count || v <= count; v++) {
        fill(buf, v);
        fprintf(st, "saving %u\n", v); fflush(st);
        double t0 = now_us();
        if (save(mode, dir, buf)) { fprintf(st, "error %u %s\n", v, strerror(errno)); fflush(st); return 1; }
        if (count) lat[v - 1] = now_us() - t0;
        fprintf(st, "saved %u\n", v); fflush(st);
        struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
        if (ms) nanosleep(&ts, NULL);
    }
    double sum = 0;
    for (unsigned i = 0; i < count; i++) sum += lat[i];
    qsort(lat, count, sizeof *lat, cmp_d);
    printf("mode=%s saves=%u save_mean_us=%.1f save_p99_us=%.1f\n",
           mode, count, sum / count, lat[(size_t)(count * 0.99) < count ? (size_t)(count * 0.99) : count - 1]);
    fclose(st);
    return 0;
}

static int do_check(int argc, char **argv)
{
    if (argc < 4) return 2;
    char path[512], line[128];
    snprintf(path, sizeof path, "%s/settings.json", argv[2]);
    unsigned saved = 0, saving = 0, v;
    FILE *st = fopen(argv[3], "r");
    if (st) {
        while (fgets(line, sizeof line, st)) {
            if (sscanf(line, "saved %u", &v) == 1) saved = v;
            if (sscanf(line, "saving %u", &v) == 1) saving = v;
        }
        fclose(st);
    }
    struct stat sb;
    const char *res;
    unsigned ver = 0;
    if (stat(path, &sb)) res = "missing";
    else if (sb.st_size == 0) res = "empty";
    else {
        static char buf[SIZE + 1];
        int fd = open(path, O_RDONLY);
        ssize_t n = fd < 0 ? -1 : read(fd, buf, SIZE);
        if (fd >= 0) close(fd);
        char want[32];
        if (n == SIZE) snprintf(want, sizeof want, "\"crc\": \"%08x\"}\n", crc(buf, SIZE - 32));
        if (n != SIZE || memcmp(buf + SIZE - 32, want, strlen(want)) || sscanf(buf, "{\"version\": %u", &ver) != 1)
            res = "corrupt";
        else if (ver >= saved) res = "new";
        else res = "old";
    }
    printf("%s version=%u saved=%u saving=%u\n", res, ver, saved, saving);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "save")) return do_save(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "check")) return do_check(argc, argv);
    fprintf(stderr, "usage: savetest save <inplace|rename|nodirsync|safe> <dir> <interval_ms> <status> [count]\n"
                    "       savetest check <dir> <status>\n");
    return 2;
}
