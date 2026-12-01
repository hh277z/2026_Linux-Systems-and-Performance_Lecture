/*
 * tvmaintd: the storage maintenance service of the TV (Assignment 12, Level 3).
 *
 *   tvmaintd -m MNT -s STATEFILE -o ota_mb [-c deleted_counter_file] [-l log]
 *
 * Every 200 ms it builds a struct maint_view (maintpolicy.h), calls
 * maint_decide() and carries out the answer:
 *   M_START_OTA  run "otawriter -f MNT/ota_new.bin -s ota_mb -y 8"; when it
 *                finishes, delete MNT/ota_cur.bin and rename ota_new.bin to it
 *   M_FSTRIM     run "fstrim MNT"
 * STATEFILE is written by tools/tvday.sh: "active|standby cycle ncycles end_time"
 * (end_time in CLOCK_MONOTONIC seconds), or "end" when the day is over.
 * The device state comes from emmcsim's control socket ("health", like reading
 * EXT_CSD BKOPS_STATUS with mmc-utils on a real board, lecture p.69-70).
 * Every decision that changes something, and every broken product rule, is
 * written to the log as one line.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "maintpolicy.h"

static FILE *logf;
static double t_start;

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static void logline(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(logf, "%7.2f ", now_s() - t_start);
    vfprintf(logf, fmt, ap);
    fputc('\n', logf);
    fflush(logf);
    va_end(ap);
}

/* "health" from emmcsim: bkops_status=, free_blocks=, gc_low=, gc_high= */
static int device_health(struct maint_view *v)
{
    const char *path = getenv("EMMC_CTL") ? getenv("EMMC_CTL") : "/tmp/emmcsim.ctl";
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof a) < 0) { if (fd >= 0) close(fd); return -1; }
    if (write(fd, "health", 6) != 6) { close(fd); return -1; }
    shutdown(fd, SHUT_WR);
    char buf[1024];
    ssize_t n, got = 0;
    while (got < (ssize_t)sizeof buf - 1 && (n = read(fd, buf + got, sizeof buf - 1 - (size_t)got)) > 0) got += n;
    close(fd);
    buf[got] = 0;
    char *p;
    if ((p = strstr(buf, "bkops_status="))) v->bkops = atoi(p + 13);
    if ((p = strstr(buf, "free_blocks="))) v->free_blocks = atoi(p + 12);
    if ((p = strstr(buf, "gc_low="))) v->gc_low = atoi(p + 7);
    if ((p = strstr(buf, "gc_high="))) v->gc_high = atoi(p + 8);
    return 0;
}

static double read_counter(const char *path)
{
    FILE *f = path ? fopen(path, "r") : NULL;
    double x = 0;
    if (f) { if (fscanf(f, "%lf", &x) != 1) x = 0; fclose(f); }
    return x;
}

static pid_t spawn(char *const argv[])
{
    pid_t p = fork();
    if (p == 0) {
        int nul = open("/dev/null", 1);
        if (nul >= 0) { dup2(nul, 1); dup2(nul, 2); }
        execvp(argv[0], argv);
        _exit(127);
    }
    return p;
}

int main(int argc, char **argv)
{
    const char *mnt = NULL, *statef = NULL, *counter = NULL, *logp = NULL;
    double ota_mb = 0;
    int c;
    while ((c = getopt(argc, argv, "m:s:o:c:l:")) != -1) {
        switch (c) {
        case 'm': mnt = optarg; break;
        case 's': statef = optarg; break;
        case 'o': ota_mb = atof(optarg); break;
        case 'c': counter = optarg; break;
        case 'l': logp = optarg; break;
        default: goto usage;
        }
    }
    if (!mnt || !statef || ota_mb <= 0) goto usage;
    logf = logp ? fopen(logp, "w") : stdout;
    if (!logf) { perror(logp); return 2; }
    t_start = now_s();
    char bin[600], ota_new[600], ota_cur[600], ota_sz[32];
    snprintf(bin, sizeof bin, "%s/bin/otawriter", getenv("LAB") ? getenv("LAB") : ".");
    snprintf(ota_new, sizeof ota_new, "%s/ota_new.bin", mnt);
    snprintf(ota_cur, sizeof ota_cur, "%s/ota_cur.bin", mnt);
    snprintf(ota_sz, sizeof ota_sz, "%.0f", ota_mb);

    struct maint_view v = { 0 };
    v.ota = OTA_WAITING;
    v.ota_mb = ota_mb;
    v.since_fstrim_s = 1e9;
    pid_t ota_pid = 0, trim_pid = 0;
    double ota_t0 = 0, trim_t = -1e9, deleted_base = 0, extra_deleted = 0;
    int last_standby = -1, rules = 0, actions = 0;

    for (;;) {
        char st[32] = "";
        double end = 0;
        FILE *f = fopen(statef, "r");
        if (f) { if (fscanf(f, "%31s %d %d %lf", st, &v.cycle, &v.ncycles, &end) < 1) st[0] = 0; fclose(f); }
        if (!strcmp(st, "end")) break;
        if (st[0]) {
            v.standby = !strcmp(st, "standby");
            v.left_s = end - now_s();
            if (v.standby != last_standby) {
                logline("state %s (cycle %d of %d), %.1f s left", st, v.cycle, v.ncycles, v.left_s);
                if (!v.standby && ota_pid) { logline("RULE OTA still running in active"); rules++; }
                if (!v.standby && trim_pid) { logline("RULE fstrim still running in active"); rules++; }
                last_standby = v.standby;
            }
        }
        /* children */
        int status;
        if (ota_pid && waitpid(ota_pid, &status, WNOHANG) == ota_pid) {
            ota_pid = 0;
            v.ota_last_s = now_s() - ota_t0;
            if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
                unlink(ota_cur);
                rename(ota_new, ota_cur);
                extra_deleted += ota_mb;                   /* the old image is gone now */
                v.ota = OTA_DONE;
                logline("OTA done in %.1f s, old image deleted", v.ota_last_s);
            } else {
                unlink(ota_new);                           /* a partial image only takes space */
                v.ota = OTA_WAITING;
                logline("OTA failed (status %d)", status);
            }
        }
        if (trim_pid && waitpid(trim_pid, &status, WNOHANG) == trim_pid) {
            trim_pid = 0;
            logline("fstrim done in %.2f s", now_s() - trim_t);
        }
        v.fstrim_running = trim_pid != 0;
        v.since_fstrim_s = now_s() - trim_t;
        double total_deleted = read_counter(counter) + extra_deleted;
        v.deleted_mb = total_deleted - deleted_base;
        if (device_health(&v)) { logline("cannot reach emmcsim"); sleep(1); continue; }

        int a = st[0] ? maint_decide(&v) : M_NONE;
        if (a == M_START_OTA && v.ota == OTA_WAITING) {
            if (!v.standby) { logline("RULE OTA started in active"); rules++; }
            char *args[] = { bin, "-f", ota_new, "-s", ota_sz, "-y", "8", NULL };
            ota_pid = spawn(args);
            ota_t0 = now_s();
            v.ota = OTA_RUNNING;
            actions++;
            logline("START_OTA  %s, %.1f s left, bkops %d, free %d", v.standby ? "standby" : "active",
                 v.left_s, v.bkops, v.free_blocks);
        } else if (a == M_FSTRIM && !trim_pid) {
            if (!v.standby) { logline("RULE fstrim in active"); rules++; }
            char *args[] = { "fstrim", (char *)mnt, NULL };
            trim_pid = spawn(args);
            trim_t = now_s();
            deleted_base = total_deleted;
            actions++;
            logline("FSTRIM     %s, %.1f s left, %.0f MB deleted since the last one, bkops %d, free %d",
                 v.standby ? "standby" : "active", v.left_s, v.deleted_mb, v.bkops, v.free_blocks);
        }
        usleep(200000);
    }
    if (ota_pid) { waitpid(ota_pid, NULL, 0); logline("RULE OTA still running when the day ended"); rules++; }
    if (trim_pid) waitpid(trim_pid, NULL, 0);
    if (v.ota != OTA_DONE) { logline("RULE OTA not done today"); rules++; }
    logline("summary: %d actions, %d rule violations, OTA %s", actions, rules, v.ota == OTA_DONE ? "done" : "not done");
    fprintf(logf, "rules=%d\nota_done=%d\n", rules, v.ota == OTA_DONE);
    return 0;
usage:
    fprintf(stderr, "usage: tvmaintd -m MNT -s STATEFILE -o ota_mb [-c deleted_counter_file] [-l log]\n");
    return 2;
}
