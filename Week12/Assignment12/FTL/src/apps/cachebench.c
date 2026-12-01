/*
 * cachebench: drive a cache store like a TV app would (Assignment 12, Level 2).
 *
 *   cachebench -d DIR -b budget_mb -k keys [-H hot_keys_pct] [-u hot_update_pct]
 *              [-s hot_kb_min:max] [-c cold_kb_min:max] [-n update_mb] [-S seed] [-R "command"]
 *
 * 1. load     put every key once, in random order (hot keys: EPG entries,
 *             cold keys: thumbnails)
 * 2. command  run the -R command (the check script uses it to reset the eMMC counters)
 * 3. update   until update_mb of values were put: hot_update_pct% of the puts
 *             update a hot key, the rest a cold key. One get per 8 puts checks
 *             a random key. Every 64th cold update deletes the key instead and
 *             puts it back later (a thumbnail that left the cache).
 * 4. verify   get every key and check its value
 * Every value carries (key, version) stamps, so a wrong or stale value is caught.
 * The last lines are key=value pairs for scripts.
 */
#define _GNU_SOURCE
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "cachestore.h"

static uint64_t rng = 0x2545F4914F6CDD1Dull;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

struct keyinfo { uint32_t ver, len; uint8_t hot, present; };

static void fill(uint8_t *b, uint64_t key, uint32_t ver, uint32_t len)
{
    uint64_t stamp[2] = { key * 0x9E3779B97F4A7C15ull, ((uint64_t)ver << 32) | (uint32_t)key };
    for (uint32_t i = 0; i < len; i++) b[i] = ((const uint8_t *)stamp)[i & 15] ^ (uint8_t)(i >> 4);
}

static int check(struct cs *s, uint64_t key, const struct keyinfo *ki, uint8_t *buf, uint8_t *want, uint64_t *bad)
{
    uint32_t len = 0;
    int rc = cs_get(s, key, buf, &len);
    if (!ki->present) {
        if (rc != 1) { (*bad)++; if (*bad <= 5) printf("ERROR key %" PRIu64 ": deleted, but get returned %d\n", key, rc); }
        return 0;
    }
    fill(want, key, ki->ver, ki->len);
    if (rc != 0 || len != ki->len || memcmp(buf, want, len)) {
        (*bad)++;
        if (*bad <= 5) printf("ERROR key %" PRIu64 ": expected version %u (%u B), get rc %d, %u B%s\n",
                              key, ki->ver, ki->len, rc, len, rc == 0 && len == ki->len ? ", wrong bytes" : "");
    }
    return 0;
}

static uint32_t pick_len(uint32_t lo, uint32_t hi) { return (lo + (uint32_t)(rnd() % (hi - lo + 1))) * 1024 - (uint32_t)(rnd() % 1024); }

int main(int argc, char **argv)
{
    const char *dir = NULL, *cmd = NULL;
    uint64_t budget_mb = 0, update_mb = 0;
    uint32_t keys = 0, hot_pct = 20, upd_pct = 90, hlo = 2, hhi = 6, clo = 6, chi = 15;
    int c;
    while ((c = getopt(argc, argv, "d:b:k:H:u:s:c:n:S:R:")) != -1) {
        switch (c) {
        case 'd': dir = optarg; break;
        case 'b': budget_mb = strtoull(optarg, NULL, 0); break;
        case 'k': keys = (uint32_t)strtoul(optarg, NULL, 0); break;
        case 'H': hot_pct = (uint32_t)atoi(optarg); break;
        case 'u': upd_pct = (uint32_t)atoi(optarg); break;
        case 's': sscanf(optarg, "%u:%u", &hlo, &hhi); break;
        case 'c': sscanf(optarg, "%u:%u", &clo, &chi); break;
        case 'n': update_mb = strtoull(optarg, NULL, 0); break;
        case 'S': rng ^= strtoull(optarg, NULL, 0) * 0x9E3779B97F4A7C15ull; break;
        case 'R': cmd = optarg; break;
        default: goto usage;
        }
    }
    if (!dir || !budget_mb || !keys || hhi * 1024 > CS_MAX_VALUE || chi * 1024 > CS_MAX_VALUE) goto usage;
    struct cs *s = cs_open(dir, budget_mb << 20, keys);
    if (!s) { perror("cs_open"); return 2; }
    struct keyinfo *ki = calloc(keys, sizeof *ki);
    uint32_t nhot = keys * hot_pct / 100;
    uint8_t *val = malloc(CS_MAX_VALUE), *buf = malloc(CS_MAX_VALUE), *want = malloc(CS_MAX_VALUE);
    uint64_t bad = 0, gets = 0;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    /* 1. load, random order */
    uint32_t *order = malloc(keys * sizeof *order);
    for (uint32_t i = 0; i < keys; i++) order[i] = i;
    for (uint32_t i = keys - 1; i > 0; i--) { uint32_t j = (uint32_t)(rnd() % (i + 1)), t = order[i]; order[i] = order[j]; order[j] = t; }
    for (uint32_t i = 0; i < keys; i++) {
        uint32_t k = order[i];
        ki[k].hot = k < nhot;
        ki[k].len = ki[k].hot ? pick_len(hlo, hhi) : pick_len(clo, chi);
        ki[k].ver = 1;
        ki[k].present = 1;
        fill(val, k, 1, ki[k].len);
        if (cs_put(s, k, val, ki[k].len, ki[k].hot ? CS_HOT : CS_COLD)) { printf("ERROR put failed during load\n"); return 2; }
    }
    struct cs_stats a;
    cs_stats(s, &a);
    printf("load: %u keys (%u hot), %.1f MB of values, store files %.1f MB\n",
           keys, nhot, a.user_bytes / 1048576.0, a.disk_bytes / 1048576.0);
    fflush(stdout);
    if (cmd && system(cmd) != 0) printf("warning: -R command failed\n");

    /* 3. updates */
    uint64_t goal = update_mb << 20, done = 0, puts = 0, dels = 0;
    while (done < goal) {
        uint64_t k = rnd() % 100 < upd_pct ? rnd() % nhot : nhot + rnd() % (keys - nhot);
        if ((puts & 7) == 7) { uint64_t q = rnd() % keys; gets++; check(s, q, &ki[q], buf, want, &bad); }
        if (!ki[k].hot && ki[k].present && rnd() % 64 == 0) {
            cs_del(s, k);
            ki[k].present = 0;
            dels++;
            continue;
        }
        ki[k].ver++;
        if (!ki[k].present) { ki[k].present = 1; ki[k].len = pick_len(clo, chi); }
        fill(val, k, ki[k].ver, ki[k].len);
        if (cs_put(s, k, val, ki[k].len, ki[k].hot ? CS_HOT : CS_COLD)) { printf("ERROR put failed\n"); return 2; }
        done += ki[k].len;
        puts++;
    }
    struct cs_stats b;
    cs_stats(s, &b);

    /* 4. verify everything */
    for (uint32_t k = 0; k < keys; k++) check(s, k, &ki[k], buf, want, &bad);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double secs = (double)(t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
    uint64_t ub = b.user_bytes - a.user_bytes, ab = b.app_bytes - a.app_bytes;
    printf("update: %" PRIu64 " puts, %" PRIu64 " deletes, %" PRIu64 " gets; %.1f MB of values, store wrote %.1f MB"
           " (compaction copies %.1f MB, %" PRIu64 " segments); store files max %.1f MB of %" PRIu64 " MB budget; %.1f s\n",
           puts, dels, gets, ub / 1048576.0, ab / 1048576.0, (b.copied_bytes - a.copied_bytes) / 1048576.0,
           b.compactions - a.compactions, b.max_disk_bytes / 1048576.0, budget_mb, secs);
    printf("verify: %u keys, %" PRIu64 " wrong\n", keys, bad);
    printf("user_bytes=%" PRIu64 "\napp_bytes=%" PRIu64 "\napp_wa=%.4f\nmax_disk_bytes=%" PRIu64 "\nbudget_bytes=%" PRIu64
           "\nerrors=%" PRIu64 "\n", ub, ab, ub ? (double)ab / ub : 0.0, b.max_disk_bytes, budget_mb << 20, bad);
    cs_close(s);
    return bad ? 1 : 0;
usage:
    fprintf(stderr, "usage: cachebench -d DIR -b budget_mb -k keys [-H hot_keys_pct] [-u hot_update_pct]"
                    " [-s hot_kb_min:max] [-c cold_kb_min:max] [-n update_mb] [-S seed] [-R command]\n");
    return 2;
}
