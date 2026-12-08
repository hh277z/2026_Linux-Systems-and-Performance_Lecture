/* jtest: Level 1 test for jlog.c.
 *
 *   jtest run   <dir> <journal_kb> <status file> <seed> [count]
 *   jtest check <dir> <journal_kb> <status file> <seed>
 *
 * run commits transactions until it is killed (or count transactions, then prints the time per
 * commit). Transaction t changes 1 to JL_MAX_TX slots chosen from the seed, and every value
 * carries (t, slot) and a checksum. Before jl_begin it writes "begin t" to the status file, after
 * jl_commit returns it writes "commit t". The status file lives outside the eMMC (/tmp).
 *
 * check opens the store (jlog recovers), reads every slot with jl_get and looks for a transaction
 * T with  last commit <= T <= last begin  such that every slot holds what it held after T:
 *   ok       found such a T
 *   lost     the slots match a T older than the last commit (a committed transaction is gone)
 *   mixed    no T matches: some slots are from a transaction and others from before it
 *   corrupt  a slot holds bytes that no transaction wrote
 */
#define _GNU_SOURCE
#include "jlog.h"
#include "../common/crc32.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define VMAGIC 0x3156544au      /* "JTV1" */

static uint64_t mix(uint64_t x)
{
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

/* the slots of transaction t */
static unsigned tx_slots(uint64_t seed, uint64_t t, unsigned *slot)
{
    uint64_t r = mix(seed * 1000003u + t);
    unsigned n = 1 + (unsigned)(r % JL_MAX_TX);
    for (unsigned i = 0; i < n; i++) {
        unsigned s;
        int dup;
        do {
            r = mix(r);
            s = (unsigned)(r % JL_SLOTS);
            dup = 0;
            for (unsigned k = 0; k < i; k++) dup |= slot[k] == s;
        } while (dup);
        slot[i] = s;
    }
    return n;
}

static void value(uint64_t seed, uint32_t t, uint32_t s, unsigned char *v)
{
    uint64_t r = mix(seed ^ ((uint64_t)t << 20) ^ s);
    for (size_t i = 16; i < JL_SLOT_SIZE; i += 8) {
        r = mix(r);
        memcpy(v + i, &r, 8);
    }
    uint32_t h[4] = { VMAGIC, t, s, crc32(v + 16, JL_SLOT_SIZE - 16) };
    memcpy(v, h, sizeof h);
}

static double now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

static int cmpd(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static int run(char **a, int argc)
{
    uint64_t seed = strtoull(a[5], NULL, 10);
    long count = argc > 6 ? atol(a[6]) : 0;
    FILE *st = fopen(a[4], "w");
    if (!st) { perror(a[4]); return 1; }
    jlog *j = jl_open(a[2], strtoul(a[3], NULL, 10));
    if (!j) { fprintf(stderr, "jtest: jl_open failed\n"); return 1; }
    const char *hook = getenv("JTEST_AFTER_OPEN");     /* l1_run.sh resets the eMMC counters here */
    if (hook && system(hook)) fprintf(stderr, "jtest: %s failed\n", hook);
    static unsigned char v[JL_SLOT_SIZE], g[JL_SLOT_SIZE];
    double *lat = count ? calloc((size_t)count, sizeof *lat) : NULL;
    long slots = 0;
    for (uint32_t t = 1; !count || t <= count; t++) {
        unsigned slot[JL_MAX_TX], n = tx_slots(seed, t, slot);
        fprintf(st, "begin %u\n", t); fflush(st);
        double t0 = now_us();
        if (jl_begin(j)) { fprintf(stderr, "jtest: jl_begin failed at %u\n", t); return 1; }
        for (unsigned i = 0; i < n; i++) {
            value(seed, t, slot[i], v);
            if (jl_put(j, slot[i], v)) { fprintf(stderr, "jtest: jl_put failed at %u\n", t); return 1; }
        }
        if (jl_commit(j)) { fprintf(stderr, "jtest: jl_commit failed at %u\n", t); return 1; }
        if (count) lat[t - 1] = now_us() - t0;
        fprintf(st, "commit %u\n", t); fflush(st);
        slots += n;
        for (unsigned i = 0; i < n; i++) {             /* jl_get must see the commit */
            value(seed, t, slot[i], v);
            if (jl_get(j, slot[i], g) || memcmp(g, v, JL_SLOT_SIZE)) {
                fprintf(stderr, "jtest: jl_get(%u) after commit %u returned another value\n", slot[i], t);
                return 1;
            }
        }
    }
    double sum = 0;
    for (long i = 0; i < count; i++) sum += lat[i];
    qsort(lat, (size_t)count, sizeof *lat, cmpd);
    printf("commits=%ld\nslots=%ld\napp_bytes=%ld\ncommit_mean_us=%.1f\ncommit_p99_us=%.1f\n",
           count, slots, slots * JL_SLOT_SIZE, sum / count, lat[(long)(count * 0.99)]);
    jl_close(j);
    return 0;
}

static int check(char **a)
{
    uint64_t seed = strtoull(a[5], NULL, 10);
    unsigned begun = 0, committed = 0, x;
    char line[64];
    FILE *st = fopen(a[4], "r");
    if (st) {
        while (fgets(line, sizeof line, st)) {
            if (sscanf(line, "begin %u", &x) == 1) begun = x;
            if (sscanf(line, "commit %u", &x) == 1) committed = x;
        }
        fclose(st);
    }
    jlog *j = jl_open(a[2], strtoul(a[3], NULL, 10));
    if (!j) { printf("corrupt open_failed committed=%u begun=%u\n", committed, begun); return 0; }
    static unsigned char v[JL_SLOT_SIZE], want[JL_SLOT_SIZE];
    static const unsigned char zero[JL_SLOT_SIZE];
    uint32_t got[JL_SLOTS];
    for (unsigned s = 0; s < JL_SLOTS; s++) {
        uint32_t h[4];
        if (jl_get(j, s, v)) { printf("corrupt get_failed slot=%u committed=%u begun=%u\n", s, committed, begun); return 0; }
        if (!memcmp(v, zero, JL_SLOT_SIZE)) { got[s] = 0; continue; }
        memcpy(h, v, sizeof h);
        if (h[0] == VMAGIC && h[2] == s && h[1] >= 1 && h[1] <= begun) {
            value(seed, h[1], s, want);
            if (!memcmp(v, want, JL_SLOT_SIZE)) { got[s] = h[1]; continue; }
        }
        printf("corrupt slot=%u committed=%u begun=%u\n", s, committed, begun);
        return 0;
    }
    jl_close(j);
    /* walk the transactions and compare the state after each one */
    uint32_t last[JL_SLOTS] = {0};
    long match = -1;
    for (uint32_t t = 0; t <= begun; t++) {
        if (t) {
            unsigned slot[JL_MAX_TX], n = tx_slots(seed, t, slot);
            for (unsigned i = 0; i < n; i++) last[slot[i]] = t;
        }
        if (!memcmp(last, got, sizeof got)) match = t;   /* the state after t */
    }
    if (match >= (long)committed) printf("ok tx=%ld committed=%u begun=%u\n", match, committed, begun);
    else if (match >= 0) printf("lost tx=%ld committed=%u begun=%u\n", match, committed, begun);
    else printf("mixed committed=%u begun=%u\n", committed, begun);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 6 && !strcmp(argv[1], "run")) return run(argv, argc);
    if (argc >= 6 && !strcmp(argv[1], "check")) return check(argv);
    fprintf(stderr, "usage: jtest run   <dir> <journal_kb> <status> <seed> [count]\n"
                    "       jtest check <dir> <journal_kb> <status> <seed>\n");
    return 2;
}
