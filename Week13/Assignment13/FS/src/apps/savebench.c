/* savebench: Level 2 test for savelib.c.
 *
 *   savebench run   <dir> <status> <rec_bytes> <rate> <window_kb> <window_ms> <settings_ms> [secs]
 *   savebench check <dir> <status> <rec_bytes> <window_kb> <window_ms>
 *
 * run appends log records of rec_bytes at <rate> per second to <dir>/app.log and saves a new
 * settings version (6 KiB) every settings_ms, the first one at the start. It runs until it is
 * killed, or for secs seconds and then prints what it wrote. Every record carries its sequence
 * number and the time it was appended. The status file (outside the eMMC) gets
 *   a <seq> <ms>     after sl_log_append returned
 *   s+ <version>     before sl_save
 *   s <version>      after sl_save returned 0
 *
 * check scans the log and loads the settings after a power cut:
 *   log      the records must be 1, 2, ... M with the right content. Every record appended more
 *            than window_ms (+ SLACK_MS) before the last append, or followed by more than
 *            window_kb of later records, must be there.
 *   settings the content must be a complete version, not older than the last save that
 *            returned, not newer than the one that was running.
 */
#define _GNU_SOURCE
#include "savelib.h"
#include "../common/crc32.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SET_SIZE 6144
#define SLACK_MS 300

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static uint64_t mix(uint64_t x)
{
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

/* record: seq (8), ms (8), filler from seq, crc of the first rec-4 bytes */
static void make_rec(unsigned char *r, size_t n, uint64_t seq, uint64_t ms)
{
    memcpy(r, &seq, 8);
    memcpy(r + 8, &ms, 8);
    uint64_t x = mix(seq);
    for (size_t i = 16; i + 4 < n; i++) { if ((i & 7) == 0) x = mix(x); r[i] = (unsigned char)(x >> (8 * (i & 7))); }
    uint32_t c = crc32(r, n - 4);
    memcpy(r + n - 4, &c, 4);
}

static void make_set(char *b, unsigned v)
{
    int n = snprintf(b, SET_SIZE, "{\"version\": %u,\n", v);
    while (n < SET_SIZE - 64) n += snprintf(b + n, SET_SIZE - n, "  \"picture_mode_%05d\": \"standard-%u\",\n", n, v);
    memset(b + n, ' ', SET_SIZE - n);
    b[SET_SIZE - 1] = '\n';
}

static int cmpd(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static int run(int argc, char **a)
{
    const char *dir = a[2];
    size_t rec = strtoul(a[4], NULL, 10);
    double rate = atof(a[5]);
    size_t win = strtoul(a[6], NULL, 10) * 1024;
    unsigned wms = (unsigned)atoi(a[7]);
    double set_ms = atof(a[8]);
    double secs = argc > 9 ? atof(a[9]) : 0;
    if (rec < 24 || rec > SL_MAX) return 2;
    FILE *st = fopen(a[3], "w");
    if (!st) { perror(a[3]); return 1; }
    char path[512];
    snprintf(path, sizeof path, "%s/app.log", dir);
    sl_log *l = sl_log_open(path, win, wms);
    if (!l) { fprintf(stderr, "savebench: sl_log_open failed\n"); return 1; }
    const char *hook = getenv("SAVEBENCH_AFTER_OPEN");
    if (hook && system(hook)) fprintf(stderr, "savebench: %s failed\n", hook);
    unsigned char *r = malloc(rec);
    static char set[SET_SIZE];
    size_t cap = secs ? (size_t)(secs * rate) + 16 : 0;
    double *alat = cap ? calloc(cap, sizeof *alat) : NULL;
    double slat_sum = 0;
    uint64_t seq = 0;
    unsigned ver = 0;
    double t0 = now_ms(), next_set = t0;
    for (;;) {
        double now = now_ms();
        if (secs && now - t0 >= secs * 1000) break;
        if (now >= next_set) {
            ver++;
            make_set(set, ver);
            fprintf(st, "s+ %u\n", ver); fflush(st);
            double s0 = now_ms();
            if (sl_save(dir, set, SET_SIZE)) { fprintf(stderr, "savebench: sl_save failed\n"); return 1; }
            slat_sum += now_ms() - s0;
            fprintf(st, "s %u\n", ver); fflush(st);
            next_set += set_ms;
        }
        double due = t0 + (double)seq * 1000.0 / rate;     /* fixed rate, catch up if late */
        now = now_ms();
        if (now < due) {
            double w = due - now;
            if (next_set - now < w) w = next_set - now;
            if (w > 0) {
                struct timespec ts = { (time_t)(w / 1000), (long)((w - (time_t)(w / 1000) * 1000) * 1e6) };
                nanosleep(&ts, NULL);
            }
            continue;
        }
        seq++;
        uint64_t ms = (uint64_t)(now_ms() - t0);
        make_rec(r, rec, seq, ms);
        double a0 = now_ms();
        if (sl_log_append(l, r, rec)) { fprintf(stderr, "savebench: sl_log_append failed\n"); return 1; }
        double a1 = now_ms();
        if (alat && seq <= cap) alat[seq - 1] = a1 - a0;
        fprintf(st, "a %llu %llu\n", (unsigned long long)seq, (unsigned long long)ms);
        fflush(st);
    }
    if (sl_log_close(l)) { fprintf(stderr, "savebench: sl_log_close failed\n"); return 1; }
    size_t n = seq < cap ? seq : cap;
    double sum = 0;
    for (size_t i = 0; i < n; i++) sum += alat[i];
    qsort(alat, n, sizeof *alat, cmpd);
    printf("records=%llu\nsaves=%u\nlog_bytes=%llu\nsettings_bytes=%llu\napp_bytes=%llu\n"
           "append_mean_us=%.1f\nappend_p99_us=%.1f\nappend_max_us=%.1f\nsave_mean_us=%.1f\nelapsed_s=%.2f\n",
           (unsigned long long)seq, ver, (unsigned long long)(seq * rec), (unsigned long long)ver * SET_SIZE,
           (unsigned long long)(seq * rec + (uint64_t)ver * SET_SIZE),
           n ? sum / n * 1e3 : 0, n ? alat[(size_t)(n * 0.99)] * 1e3 : 0, n ? alat[n - 1] * 1e3 : 0,
           ver ? slat_sum / ver * 1e3 : 0, (now_ms() - t0) / 1000);
    return 0;
}

struct scanstate { size_t rec; uint64_t next; int bad; };

static int on_rec(const void *p, size_t len, void *arg)
{
    struct scanstate *s = arg;
    static unsigned char want[SL_MAX];
    uint64_t seq, ms;
    if (len != s->rec) { s->bad = 1; return 1; }
    memcpy(&seq, p, 8);
    memcpy(&ms, (const char *)p + 8, 8);
    make_rec(want, len, seq, ms);
    if (seq != s->next || memcmp(p, want, len)) { s->bad = 1; return 1; }
    s->next++;
    return 0;
}

static int check(char **a)
{
    const char *dir = a[2];
    size_t rec = strtoul(a[4], NULL, 10);
    double win = strtod(a[5], NULL) * 1024;
    double wms = atof(a[6]);
    FILE *st = fopen(a[3], "r");
    if (!st) { perror(a[3]); return 1; }
    /* times of every appended record, last returned save, last started save */
    size_t cap = 1 << 16, n = 0;
    uint64_t *ms = malloc(cap * sizeof *ms);
    unsigned saved = 0, saving = 0;
    char line[96];
    while (fgets(line, sizeof line, st)) {
        unsigned long long s, t;
        unsigned v;
        if (sscanf(line, "a %llu %llu", &s, &t) == 2) {
            if (s != n + 1) continue;
            if (n == cap) ms = realloc(ms, (cap *= 2) * sizeof *ms);
            ms[n++] = t;
        } else if (sscanf(line, "s+ %u", &v) == 1) saving = v;
        else if (sscanf(line, "s %u", &v) == 1) saved = v;
    }
    fclose(st);
    char path[512];
    snprintf(path, sizeof path, "%s/app.log", dir);
    struct scanstate ss = { rec, 1, 0 };
    int got = sl_log_scan(path, on_rec, &ss);
    uint64_t m = ss.next - 1;                 /* records 1..m are there and correct */
    /* the newest record that must be there */
    uint64_t need = 0;
    if (n) {
        double tl = (double)ms[n - 1];
        for (size_t i = 0; i < n; i++)
            if ((double)ms[i] + wms + SLACK_MS <= tl) need = i + 1;
        uint64_t by_bytes = (uint64_t)(win / (double)rec);       /* records that may still be lost */
        if (n > by_bytes + 1 && n - by_bytes - 1 > need) need = n - by_bytes - 1;
    }
    const char *log = ss.bad ? "log_bad_record" : got < 0 ? "log_missing" : m < need ? "log_lost" : m > n ? "log_extra" : "log_ok";
    /* settings */
    static char buf[SL_MAX], want[SET_SIZE];
    int len = sl_load(dir, buf, sizeof buf);
    unsigned v = 0;
    const char *set;
    if (len < 0) set = saved ? "settings_none" : "settings_ok";
    else if (len != SET_SIZE || sscanf(buf, "{\"version\": %u", &v) != 1) set = "settings_bad";
    else {
        make_set(want, v);
        if (memcmp(buf, want, SET_SIZE)) set = "settings_bad";
        else if (v < saved) set = "settings_old";
        else if (v > saving) set = "settings_bad";
        else set = "settings_ok";
    }
    int ok = !strcmp(log, "log_ok") && !strcmp(set, "settings_ok");
    printf("%s %s %s records=%llu appended=%zu need=%llu lost=%llu settings=%u saved=%u saving=%u\n",
           ok ? "ok" : "FAIL", log, set, (unsigned long long)m, n, (unsigned long long)need,
           (unsigned long long)(n > m ? n - m : 0), v, saved, saving);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 9 && !strcmp(argv[1], "run")) return run(argc, argv);
    if (argc >= 7 && !strcmp(argv[1], "check")) return check(argv);
    fprintf(stderr, "usage: savebench run   <dir> <status> <rec_bytes> <rate> <window_kb> <window_ms> <settings_ms> [secs]\n"
                    "       savebench check <dir> <status> <rec_bytes> <window_kb> <window_ms>\n");
    return 2;
}
