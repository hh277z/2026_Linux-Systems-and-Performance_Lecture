/* applaunch: the app start of exercise 4. Three phases run one after another, and the program
 * prints only the total launch time. Finding out where the time went is the exercise.
 *
 *   applaunch [--threads N] [--iters N] [--lock global|split] [--log every|batch]
 *             [--load serial|parallel] [--appdir DIR] [--logfile FILE]
 *
 *   load   the libraries under DIR (SquashFS) are read: the first 64 KiB of each, then a few
 *          random 4 KiB pages, with readahead off. serial: the main thread reads them one after
 *          another. parallel: 4 threads "load-0".."load-3" read them together, so several reads
 *          are in flight
 *   init   N threads "init-0".."init-(N-1)" each run ITERS steps: CPU work, then a short update of a
 *          shared registry under a mutex (global: one mutex for all, split: one per thread)
 *   log    the main thread writes 200 lines to the launch log, with fsync after every line
 *          (every) or once at the end (batch)
 */
#include "common.h"
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define OUT_US 900 /* CPU work per step outside the lock */
#define IN_US  450 /* CPU work per step inside the lock */
#define MAXT   16

static int nthreads = 4, iters = 150, split = 0, every = 1, parload = 0;
static const char *appdir = "/mnt/sq", *logfile = "/mnt/emmc/launch.log";
static pthread_mutex_t mu[MAXT];
static long registry[MAXT];

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static char *names[512];
static int nfiles;

static void load_file(int i, char *buf)
{
    char p[1024];
    uint64_t seed = 12345 + (uint64_t)i;
    snprintf(p, sizeof p, "%s/%s", appdir, names[i]);
    int fd = open(p, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) {
        perror(p);
        exit(1);
    }
    posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM); // no readahead: only the blocks we touch
    for (off_t o = 0; o < 65536 && o < st.st_size; o += 4096) {
        if (pread(fd, buf, 4096, o) < 0) {
            perror("pread");
            exit(1);
        }
    }
    long pages = st.st_size / 4096;
    for (int k = 0; k < 8 && pages > 16; k++) {
        off_t o = (off_t)(16 + rng_next(&seed) % (uint64_t)(pages - 16)) * 4096;
        if (pread(fd, buf, 4096, o) < 0) {
            perror("pread");
            exit(1);
        }
    }
    close(fd);
}

static void *loader_main(void *arg)
{
    long id = (long)arg;
    char name[16], buf[4096];
    snprintf(name, sizeof name, "load-%ld", id);
    pthread_setname_np(pthread_self(), name);
    /* 각 로더는 자신의 번호부터 시작해 네 번째 파일마다 읽는다. */
    for (int i = (int)id; i < nfiles; i += 4) {
        load_file(i, buf);
    }
    return NULL;
}

static void load(void)
{
    DIR *d = opendir(appdir);
    if (!d) {
        perror(appdir);
        exit(1);
    }
    struct dirent *e;
    while ((e = readdir(d)) && nfiles < 512) {
        if (e->d_name[0] != '.') {
            names[nfiles++] = strdup(e->d_name);
        }
    }
    closedir(d);
    qsort(names, (size_t)nfiles, sizeof *names, cmp_str);
    if (parload) {
        pthread_t t[4];
        for (long i = 0; i < 4; i++) {
            pthread_create(&t[i], NULL, loader_main, (void *)i);
        }
        for (int i = 0; i < 4; i++) {
            pthread_join(t[i], NULL);
        }
    } else {
        static char buf[4096];
        for (int i = 0; i < nfiles; i++) {
            load_file(i, buf);
        }
    }
}

static void *init_main(void *arg)
{
    long id = (long)arg;
    char name[16];
    snprintf(name, sizeof name, "init-%ld", id);
    pthread_setname_np(pthread_self(), name);
    pthread_mutex_t *m = split ? &mu[id] : &mu[0];
    for (int i = 0; i < iters; i++) {
        burn_cpu_us(OUT_US);
        pthread_mutex_lock(m); // KEY global: every thread waits here for the others
        burn_cpu_us(IN_US);
        registry[split ? id : 0]++;
        pthread_mutex_unlock(m);
    }
    return NULL;
}

static void init(void)
{
    pthread_t t[MAXT];
    for (long i = 0; i < nthreads; i++) {
        pthread_create(&t[i], NULL, init_main, (void *)i);
    }
    for (int i = 0; i < nthreads; i++) {
        pthread_join(t[i], NULL);
    }
}

static void logphase(void)
{
    int fd = open(logfile, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) {
        perror(logfile);
        exit(1);
    }
    char line[256];
    for (int i = 0; i < 200; i++) {
        int n = snprintf(line,
                         sizeof line,
                         "%06d launch step %03d: component ready, state=ok\n",
                         getpid() % 1000000,
                         i);
        if (write(fd, line, (size_t)n) != n) {
            perror("write");
            exit(1);
        }
        if (every && fsync(fd)) {
            perror("fsync");
            exit(1);
        }
    }
    if (!every && fsync(fd)) {
        perror("fsync");
        exit(1);
    }
    close(fd);
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--threads") && i + 1 < argc) {
            nthreads = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--iters") && i + 1 < argc) {
            iters = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--lock") && i + 1 < argc) {
            split = !strcmp(argv[++i], "split");
        } else if (!strcmp(argv[i], "--log") && i + 1 < argc) {
            every = strcmp(argv[++i], "batch") != 0;
        } else if (!strcmp(argv[i], "--load") && i + 1 < argc) {
            parload = !strcmp(argv[++i], "parallel");
        } else if (!strcmp(argv[i], "--appdir") && i + 1 < argc) {
            appdir = argv[++i];
        } else if (!strcmp(argv[i], "--logfile") && i + 1 < argc) {
            logfile = argv[++i];
        } else {
            fprintf(stderr,
                    "usage: applaunch [--threads N] [--iters N] [--lock global|split] [--log "
                    "every|batch] [--load serial|parallel] [--appdir DIR] [--logfile FILE]\n");
            return 2;
        }
    }
    if (nthreads < 1 || nthreads > MAXT) {
        nthreads = 4;
    }
    for (int i = 0; i < MAXT; i++) {
        pthread_mutex_init(&mu[i], NULL);
    }
    double t0 = now_us();
    /* 측정 범위는 세 단계 전체다. 대기 구간은 perf와 bpftrace로 추정한다. */
    load();
    init();
    logphase();
    printf("launch_ms=%.0f threads=%d iters=%d lock=%s log=%s load=%s\n",
           (now_us() - t0) / 1000,
           nthreads,
           iters,
           split ? "split" : "global",
           every ? "every" : "batch",
           parload ? "parallel" : "serial");
    return 0;
}
