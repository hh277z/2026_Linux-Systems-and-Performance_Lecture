/* common.h: small helpers shared by the Week 14 programs. */
#ifndef W14_COMMON_H
#define W14_COMMON_H
#define _GNU_SOURCE
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

static inline double now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

static inline double thread_cpu_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

/* Spend <us> microseconds of CPU time in this thread. When the thread waits for a CPU
 * (another task runs, or the cgroup is throttled), the wall time grows but the CPU work stays. */
static inline void burn_cpu_us(double us)
{
    volatile uint64_t x = 0;
    double end = thread_cpu_us() + us;
    while (thread_cpu_us() < end) {
        for (int i = 0; i < 200; i++) {
            x += (uint64_t)i * 2654435761u;
        }
    }
}

static inline void sleep_us(double us)
{
    if (us <= 0) {
        return;
    }
    struct timespec t = {(time_t)(us / 1e6), (long)((us - (time_t)(us / 1e6) * 1e6) * 1e3)};
    nanosleep(&t, NULL);
}

static inline uint64_t rng_next(uint64_t *s)
{
    uint64_t x = *s;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return *s = x;
}

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

/* 오름차순으로 정렬한 뒤 (n - 1) × p/100에 가장 가까운 인덱스를 쓴다. */
static inline double pct(double *v, int n, double p)
{
    if (n <= 0) {
        return 0;
    }
    qsort(v, (size_t)n, sizeof *v, cmp_double);
    int i = (int)(p / 100.0 * (n - 1) + 0.5);
    return v[i < 0 ? 0 : i >= n ? n - 1 : i];
}
#endif
