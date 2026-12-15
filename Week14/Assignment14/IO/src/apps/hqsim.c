/*
 * hqsim: runs the host queue policy (src/emmcsim/hostq.c) against a simple model of the
 * device, without emmcsim, nbd or the kernel. Time is simulated, so the result is the
 * same on every laptop.
 *
 *   hqsim ota   [seconds] [seed]   OTA writer (4 x 512 KiB writes in flight) + one 4 KiB read every 10 ms
 *   hqsim scan  [seconds] [seed]   OTA writer + a reader that keeps 8 x 512 KiB reads in flight
 *   hqsim mixed [seconds] [seed]   random reads, writes, FLUSH and TRIM of random sizes
 *
 * Device model (one command at a time, fitted to emmcsim with tv.conf):
 *   read part   55 us + 4.4 us per KiB      write part  30 us + 16 us per KiB
 *   FLUSH       500 us                      TRIM part   50 us
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "../emmcsim/hostq.h"

#define NSLOT 64

struct slot {
    struct hq_req r;    /* first member */
    int used, inq, src; /* src: generator that issued it */
    uint64_t seq, t_queued, wait;
    uint64_t done_bytes, next_off;
    uint64_t t_arrive;
};
static struct slot pool[NSLOT];
static uint64_t now, seq, end_us;
static int nwait, running = -1; /* slot running on the device */
static uint64_t part_bytes, part_end;
static uint64_t bad, maxq, errors;

/* results */
#define HN 200000
static uint32_t rwait_h[HN], rlat_h[HN]; /* 10 us bins */
static uint64_t rwait_n, rwait_max, wpart_max, wpart_n;
static uint64_t bytes_by_src[4], reqs_by_src[4], read_parts_split, write_split;

static void hadd(uint32_t *h, uint64_t us)
{
    uint64_t i = us / 10;
    h[i < HN ? i : HN - 1]++;
}
static double hpct(const uint32_t *h, uint64_t n, double p)
{
    if (!n) {
        return 0;
    }
    uint64_t want = (uint64_t)(p / 100.0 * n + 0.5), acc = 0;
    if (want < 1) {
        want = 1;
    }
    for (int i = 0; i < HN; i++) {
        acc += h[i];
        if (acc >= want) {
            return i * 10.0;
        }
    }
    return (HN - 1) * 10.0;
}

static uint64_t rng = 88172645463325252ull;
static uint64_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}

static uint64_t part_time(int op, uint64_t bytes)
{
    double kib = bytes / 1024.0;
    switch (op) {
    case HQ_READ:
        return (uint64_t)(55 + 4.4 * kib);
    case HQ_WRITE:
        return (uint64_t)(30 + 16.0 * kib);
    case HQ_FLUSH:
        return 500;
    default:
        return 50;
    }
}

static int is_waiting(const struct hq_req *r)
{
    uintptr_t p = (uintptr_t)r, b = (uintptr_t)pool;
    if (!r || p < b || p >= b + sizeof pool || (p - b) % sizeof(struct slot)) {
        return 0;
    }
    const struct slot *s = (const struct slot *)r;
    return s->used && s->inq;
}

static void enter(struct slot *s)
{
    s->t_queued = now;
    s->r.queued_us = now;
    s->inq = 1;
    s->seq = seq++;
    if ((uint64_t)++nwait > maxq) {
        maxq = (uint64_t)nwait;
    }
    hq_add(&s->r, now);
}

static int issue(int src, int op, uint64_t off, uint32_t len)
{
    struct slot *s = NULL;
    for (int i = 0; i < NSLOT; i++) {
        if (!pool[i].used) {
            s = &pool[i];
            break;
        }
    }
    if (!s) {
        fprintf(stderr, "hqsim: no free slot\n");
        exit(2);
    }
    memset(s, 0, sizeof *s);
    s->used = 1;
    s->src = src;
    s->r.op = op;
    s->r.off = off;
    s->r.len = s->r.total = len;
    s->r.arrive_us = now;
    s->t_arrive = now;
    s->next_off = off;
    enter(s);
    return (int)(s - pool);
}

static void dispatch(void)
{
    if (running >= 0 || nwait == 0) {
        return;
    }
    uint32_t bytes = 0;
    struct hq_req *r = hq_next(now, &bytes);
    int ok = is_waiting(r);
    if (ok && r->op != HQ_FLUSH) {
        ok = bytes > 0 && bytes <= r->len && (bytes == r->len || bytes % 4096 == 0);
    }
    struct slot *s = (struct slot *)r;
    if (!ok) {
        bad++;
        s = NULL;
        for (int i = 0; i < NSLOT; i++) {
            if (pool[i].used && pool[i].inq && (!s || pool[i].seq < s->seq)) {
                s = &pool[i];
            }
        }
        bytes = s->r.len;
    }
    if (s->r.op == HQ_FLUSH) {
        bytes = 0;
    }
    if (s->r.off != s->next_off) {
        errors++;
    }
    s->inq = 0;
    nwait--;
    uint64_t w = now - s->t_queued;
    s->wait += w;
    if (s->r.op == HQ_WRITE) {
        wpart_n++;
        if (w > wpart_max) {
            wpart_max = w;
        }
    }
    running = (int)(s - pool);
    part_bytes = bytes;
    part_end = now + part_time(s->r.op, bytes);
}

/* generators */
static const char *scen;
static int ota_inflight, scan_inflight;
static uint64_t ota_off, next_front, next_mixed;
static uint64_t ota_base = 256ull << 20, ota_span = 256ull << 20;

static void on_done(struct slot *s)
{
    int src = s->src;
    /* 종료 후 남은 요청도 검증하되 측정 구간의 처리량에 넣지 않는다. */
    if (now <= end_us) {
        bytes_by_src[src] += s->r.total;
    }
    reqs_by_src[src]++;
    if (s->r.op == HQ_READ) {
        rwait_n++;
        hadd(rwait_h, s->wait);
        hadd(rlat_h, now - s->t_arrive);
        if (s->wait > rwait_max) {
            rwait_max = s->wait;
        }
        if (s->r.parts > 1) {
            read_parts_split++;
        }
    }
    if (s->r.op == HQ_WRITE && s->r.parts > 1) {
        write_split++;
    }
    if (s->done_bytes != s->r.total) {
        errors++;
    }
    s->used = 0;
    if (src == 0) {
        ota_inflight--;
    }
    if (src == 2) {
        scan_inflight--;
    }
}

static void part_finished(void)
{
    struct slot *s = &pool[running];
    running = -1;
    s->r.off += part_bytes;
    s->r.len -= (uint32_t)part_bytes;
    s->done_bytes += part_bytes;
    s->next_off = s->r.off;
    s->r.parts++;
    if (s->r.len > 0) {
        enter(s);
    } else {
        on_done(s);
    }
}

static void feed(void)
{
    int ota = strcmp(scen, "mixed") != 0;
    while (ota && ota_inflight < 4) {
        issue(0, HQ_WRITE, ota_base + ota_off, 512 * 1024);
        ota_off = (ota_off + 512 * 1024) % ota_span;
        ota_inflight++;
    }
    if (!strcmp(scen, "ota") && now >= next_front) {
        issue(1, HQ_READ, (rnd() % 16384) * 4096, 4096);
        next_front += 10000;
    }
    if (!strcmp(scen, "scan")) {
        while (scan_inflight < 8) {
            issue(2, HQ_READ, (rnd() % 128) * 524288, 524288);
            scan_inflight++;
        }
    }
    if (!strcmp(scen, "mixed") && now >= next_mixed) {
        int k = (int)(rnd() % 100), busy = 0;
        for (int i = 0; i < NSLOT; i++) {
            busy += pool[i].used;
        }
        if (busy < NSLOT - 2) {
            uint32_t len = (uint32_t)(1 + rnd() % 64) * 4096;
            uint64_t off = (rnd() % 1024) * 4096;
            if (k < 45) {
                issue(3, HQ_READ, off, len);
            } else if (k < 85) {
                issue(3, HQ_WRITE, off, len);
            } else if (k < 93) {
                issue(3, HQ_FLUSH, 0, 0);
            } else {
                issue(3, HQ_TRIM, off, len);
            }
        }
        next_mixed = now + 200 + rnd() % 3000;
    }
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: hqsim ota|scan|mixed [seconds] [seed]\n");
        return 2;
    }
    scen = argv[1];
    if (strcmp(scen, "ota") && strcmp(scen, "scan") && strcmp(scen, "mixed")) {
        fprintf(stderr, "hqsim: unknown scenario %s\n", scen);
        return 2;
    }
    double secs = argc > 2 ? atof(argv[2]) : 10;
    if (argc > 3) {
        rng ^= strtoull(argv[3], NULL, 0) * 0x9E3779B97F4A7C15ull;
    }
    if (!(secs >= 0.001 && secs <= 86400)) {
        fprintf(stderr, "hqsim: seconds must be in [0.001, 86400]\n");
        return 2;
    }
    end_us = (uint64_t)(secs * 1e6);
    hq_init();
    next_front = 1000;
    for (;;) {
        if (now < end_us) {
            feed();
        }
        dispatch();
        uint64_t t = UINT64_MAX; /* next timed arrival */
        if (now < end_us) {
            if (!strcmp(scen, "ota")) {
                t = next_front;
            }
            if (!strcmp(scen, "mixed")) {
                t = next_mixed;
            }
            if (t > end_us) {
                t = end_us;
            }
        }
        if (running >= 0 && part_end <= t) {
            now = part_end;
            part_finished();
        } else if (t != UINT64_MAX) {
            now = t;
        } else if (running >= 0) {
            now = part_end;
            part_finished();
        } else {
            break;
        }
    }
    int left = 0;
    for (int i = 0; i < NSLOT; i++) {
        left += pool[i].used;
    }
    printf("scenario=%s\nseconds=%g\n", scen, secs);
    printf("bad_picks=%lu\nerrors=%lu\nnot_completed=%d\nmax_queue=%lu\n",
           (unsigned long)bad,
           (unsigned long)errors,
           left,
           (unsigned long)maxq);
    printf("read_reqs=%lu\nread_qwait_p50_us=%.0f\nread_qwait_p99_us=%.0f\nread_qwait_max_us=%"
           "lu\nread_lat_p99_us=%.0f\n",
           (unsigned long)rwait_n,
           hpct(rwait_h, rwait_n, 50),
           hpct(rwait_h, rwait_n, 99),
           (unsigned long)rwait_max,
           hpct(rlat_h, rwait_n, 99));
    printf("write_parts=%lu\nwrite_part_wait_max_us=%lu\nwrite_split_reqs=%lu\n",
           (unsigned long)wpart_n,
           (unsigned long)wpart_max,
           (unsigned long)write_split);
    printf("ota_mbps=%.1f\nscan_mbps=%.1f\nmixed_reqs=%lu\n",
           bytes_by_src[0] / secs / 1e6,
           bytes_by_src[2] / secs / 1e6,
           (unsigned long)reqs_by_src[3]);
    return (bad || errors || left) ? 1 : 0;
}
