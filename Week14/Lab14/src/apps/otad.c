/* otad: the background program of exercise 3. It writes an OTA update image the way a downloader
 * does: large sequential writes with O_DIRECT, over and over, until it is stopped (SIGTERM/SIGINT).
 *
 *   otad <file> <MiB> [chunk_kb]
 *
 * On exit it prints how much it wrote and at what rate.
 */
#include "common.h"
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t stop;
static void on_sig(int s)
{
    (void)s;
    stop = 1;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: otad <file> <MiB> [chunk_kb]\n");
        return 2;
    }
    long mb = atol(argv[2]), ck = argc > 3 ? atol(argv[3]) : 512;
    if (mb < 1 || ck < 4 || ck % 4 || ck > mb * 1024) {
        fprintf(stderr, "otad: chunk must be a multiple of 4 KiB and fit the file\n");
        return 2;
    }
    size_t chunk = (size_t)ck * 1024, total = (size_t)mb << 20;
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);
    int fd = open(argv[1], O_WRONLY | O_CREAT | O_DIRECT, 0644);
    if (fd < 0) {
        perror(argv[1]);
        return 1;
    }
    int rc = posix_fallocate(fd, 0, (off_t)total);
    if (rc) {
        fprintf(stderr, "posix_fallocate: %s\n", strerror(rc));
        return 1;
    }
    void *buf;
    if (posix_memalign(&buf, 4096, chunk)) {
        return 1;
    }
    memset(buf, 0x5a, chunk);
    double t0 = now_us();
    size_t off = 0, written = 0;
    while (!stop) {
        ssize_t w =
            pwrite(fd, buf, chunk, (off_t)off); // KEY 512 KiB at a time, straight to the device
        if (w < 0) {
            if (stop) {
                break;
            }
            perror("pwrite");
            return 1;
        }
        if ((size_t)w != chunk) {
            fprintf(stderr, "otad: short write\n");
            return 1;
        }
        written += (size_t)w;
        off += chunk;
        if (off + chunk > total) {
            off = 0;
            if (fdatasync(fd)) {
                perror("fdatasync");
                return 1;
            }
        }
    }
    double s = (now_us() - t0) / 1e6;
    printf("otad written_mib=%.1f mibps=%.1f\n",
           written / 1048576.0,
           written / 1048576.0 / (s > 0 ? s : 1));
    free(buf);
    close(fd);
    return 0;
}
