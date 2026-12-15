/* svc: the background service of exercise 5. What it does depends on the situation (A, B, C).
 *
 *   svc <A|B|C> <secs> <work file>
 *
 *   A  answers queries on /tmp/week14-svc.sock, each after a slow lookup
 *   B  rebuilds an index: three threads, each computes for 20 ms and rests for 40 ms
 *   C  stores a download as it arrives: 2 MiB at a time in 1 MiB O_DIRECT writes to <work file>,
 *      then waits 40~80 ms for more data
 *
 * tools/lab.sh runs it on the same CPU as frontui (taskset -c 0).
 */
#include "common.h"
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define SVC_SOCK  "/tmp/week14-svc.sock"
#define LOOKUP_US 18000

static double end_us;
static const char *wfile;

static void *query_main(void *arg)
{
    (void)arg;
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    strcpy(a.sun_path, SVC_SOCK);
    unlink(SVC_SOCK);
    int ls = socket(AF_UNIX, SOCK_STREAM, 0);
    if (ls < 0 || bind(ls, (struct sockaddr *)&a, sizeof a) || listen(ls, 4)) {
        perror(SVC_SOCK);
        exit(EXIT_FAILURE);
    }
    chmod(SVC_SOCK, 0666);
    while (now_us() < end_us) {
        int s = accept(ls, NULL, NULL);
        if (s < 0) {
            break;
        }
        char c;
        while (now_us() < end_us && read(s, &c, 1) == 1) {
            burn_cpu_us(300);
            sleep_us(LOOKUP_US); // KEY waits for its own data source
            if (send(s, &c, 1, MSG_NOSIGNAL) != 1) {
                break;
            }
        }
        close(s);
    }
    close(ls);
    unlink(SVC_SOCK);
    return NULL;
}

static void *index_main(void *arg)
{
    (void)arg;
    while (now_us() < end_us) {
        burn_cpu_us(20000);
        sleep_us(40000);
    }
    return NULL;
}

static void *store_main(void *arg)
{
    (void)arg;
    size_t chunk = 1024 * 1024, total = 128u << 20, off = 0, n = 0;
    uint64_t seed = 7;
    int fd = open(wfile, O_WRONLY | O_CREAT | O_DIRECT, 0644);
    void *buf;
    if (fd < 0) {
        perror(wfile);
        exit(EXIT_FAILURE);
    }
    int rc = posix_fallocate(fd, 0, (off_t)total);
    if (!rc) {
        rc = posix_memalign(&buf, 4096, chunk);
    }
    if (rc) {
        fprintf(stderr, "svc: %s: %s\n", wfile, strerror(rc));
        exit(EXIT_FAILURE);
    }
    memset(buf, 0x3c, chunk);
    while (now_us() < end_us) {
        if (pwrite(fd, buf, chunk, (off_t)off) != (ssize_t)chunk) {
            fprintf(stderr, "svc: could not write a full chunk\n");
            exit(EXIT_FAILURE);
        }
        off = off + 2 * chunk > total ? 0 : off + chunk;
        if (++n % 2 == 0) {
            /* 한 번에 2 MiB를 쓰고 다음 다운로드 구간을 기다린다. */
            sleep_us(40000 + (double)(rng_next(&seed) % 40000));
        }
    }
    free(buf);
    close(fd);
    return NULL;
}

int main(int argc, char **argv)
{
    if (argc < 4 || strlen(argv[1]) != 1 || !strchr("ABC", argv[1][0]) || !(atof(argv[2]) > 0)) {
        fprintf(stderr, "usage: svc <A|B|C> <secs> <work file>\n");
        return 2;
    }
    end_us = now_us() + atof(argv[2]) * 1e6;
    wfile = argv[3];

    void *(*worker)(void *) = query_main;
    int n = 1;
    if (argv[1][0] == 'B') {
        worker = index_main;
        n = 3;
    } else if (argv[1][0] == 'C') {
        worker = store_main;
    }

    pthread_t t[3];
    for (int i = 0; i < n; i++) {
        int rc = pthread_create(&t[i], NULL, worker, NULL);
        if (rc) {
            fprintf(stderr, "svc: pthread_create: %s\n", strerror(rc));
            return 1;
        }
    }
    if (argv[1][0] == 'A') { // accept() blocks: stop the listener when the time is up
        sleep_us(end_us - now_us());
        unlink(SVC_SOCK);
        return 0;
    }
    for (int i = 0; i < n; i++) {
        pthread_join(t[i], NULL);
    }
    return 0;
}
