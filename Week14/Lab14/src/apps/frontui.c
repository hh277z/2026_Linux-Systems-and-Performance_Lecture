/* frontui: the foreground app of exercise 5. The "ui" thread draws a frame every 16.7 ms:
 * CPU work (layout and drawing), one 4 KiB read of a thumbnail (O_DIRECT), then an update of the
 * shared state under a mutex. The "cache" thread waits 12 ms between updates.
 * If the background service offers its socket (/tmp/week14-svc.sock), the refresh asks the service.
 *
 *   frontui <data file> <secs>
 *
 * Output: frames, frames that missed the 16.7 ms deadline, frame time p50/p99/max.
 */
#include "common.h"
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define FRAME_US 16667
#define WORK_US  5000
#define SVC_SOCK "/tmp/week14-svc.sock"

static pthread_mutex_t state_mu = PTHREAD_MUTEX_INITIALIZER;
static long state;
static atomic_int done; /* ui에서 종료를 알리고 cache가 확인한다. */

static int svc_connect(void)
{
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    strcpy(a.sun_path, SVC_SOCK);
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s >= 0 && connect(s, (struct sockaddr *)&a, sizeof a) == 0) {
        return s;
    }
    if (s >= 0) {
        close(s);
    }
    return -1;
}

static void *cache_main(void *arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "cache");
    int s = svc_connect();
    char c = 'q';
    while (!done) {
        pthread_mutex_lock(&state_mu);
        if (s >= 0 && (send(s, &c, 1, MSG_NOSIGNAL) != 1 || read(s, &c, 1) != 1)) {
            close(s);
            s = -1;
        } // KEY asks the service while holding the state
        state++;
        pthread_mutex_unlock(&state_mu);
        sleep_us(12000);
    }
    if (s >= 0) {
        close(s);
    }
    return NULL;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: frontui <data file> <secs>\n");
        return 2;
    }
    double secs = atof(argv[2]);
    if (!(secs > 0 && secs <= 86400)) {
        return 2;
    }
    int fd = open(argv[1], O_RDONLY | O_DIRECT);
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) {
        perror(argv[1]);
        return 1;
    }
    long nblk = st.st_size / 4096;
    void *buf;
    if (nblk < 1 || posix_memalign(&buf, 4096, 4096)) {
        return 1;
    }
    pthread_setname_np(pthread_self(), "ui");
    pthread_t ct;
    if (pthread_create(&ct, NULL, cache_main, NULL)) {
        fprintf(stderr, "cache thread creation failed\n");
        return 1;
    }
    int cap = (int)(secs * 1e6 / FRAME_US) + 16, n = 0, miss = 0;
    double *ft = calloc((size_t)cap, sizeof *ft);
    if (!ft) {
        done = 1;
        pthread_join(ct, NULL);
        close(fd);
        free(buf);
        return 1;
    }
    uint64_t seed = 42;
    double t0 = now_us(), next = t0;
    while (now_us() - t0 < secs * 1e6 && n < cap) {
        double a = now_us();
        burn_cpu_us(WORK_US); // layout and drawing
        off_t off = (off_t)(rng_next(&seed) % (uint64_t)nblk) * 4096;
        if (pread(fd, buf, 4096, off) != 4096) {
            perror("pread");
            return 1;
        } // a thumbnail
        pthread_mutex_lock(&state_mu); // KEY shared with "cache"
        state++;
        pthread_mutex_unlock(&state_mu);
        double d = now_us() - a;
        ft[n++] = d;
        if (d > FRAME_US) {
            miss++;
        }
        next += FRAME_US;
        if (next < now_us()) {
            next = now_us(); // a late frame starts the next one at once
        }
        sleep_us(next - now_us());
    }
    done = 1;
    pthread_join(ct, NULL);
    double mx = 0;
    for (int i = 0; i < n; i++) {
        if (ft[i] > mx) {
            mx = ft[i];
        }
    }
    double p99 = pct(ft, n, 99), p50 = pct(ft, n, 50);
    printf("frames=%d missed=%d p50_ms=%.1f p99_ms=%.1f max_ms=%.1f\n",
           n,
           miss,
           p50 / 1000,
           p99 / 1000,
           mx / 1000);
    return 0;
}
