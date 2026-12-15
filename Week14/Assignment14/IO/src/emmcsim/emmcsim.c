/*
 * emmcsim.c: nbdkit plugin glue.
 *
 *   nbdkit -f -U /tmp/emmcsim.sock --threads 32 ./bin/emmcsim.so conf=conf/tv.conf [key=value ...]
 *   sudo nbd-client -unix /tmp/emmcsim.sock -b 4096 /dev/nbd0
 *
 * Keys on the command line override the ones in conf=. All times are in
 * microseconds and are multiplied by time_scale (0 = count only).
 *
 * Control socket (ctl=, default /tmp/emmcsim.ctl), used by bin/emmcctl:
 *   stat | stat raw | reset | trace | trace clear | powercut | conf
 *   health | blocks | timing <time_scale>
 */
#define _GNU_SOURCE
#define NBDKIT_API_VERSION 2
#include <nbdkit-plugin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include "emmc.h"
#include "hostq.h"

#define THREAD_MODEL NBDKIT_THREAD_MODEL_PARALLEL
#ifndef NBDKIT_HANDLE_NOT_NEEDED /* older nbdkit */
#define NBDKIT_HANDLE_NOT_NEEDED ((void *)&dev_dead)
#endif

struct cfg cfg;
struct stats st;
pthread_mutex_t dev_lock = PTHREAD_MUTEX_INITIALIZER;
int dev_dead;

/* Values as written by the user, before time_scale (microseconds, ms, KB). */
static struct {
    double t_r, t_prog, t_bers, t_cmd, phase, bg_idle_ms;
    uint64_t page_kb, buffer_kb;
} raw = {
    60,
    1000,
    3000, /* Week 11 lecture p.32, p.42, p.44, p.45: TLC tR, tPROG, tBERS */
    1,    /* Week 11 p.32: command < 1 us */
    40,   /* Week 11: a suspended read finishes in about 0.1 ms */
    0,    /* no background GC unless asked */
    16,
    16, /* 16 KB page, one 16 KB SRAM slot */
};

static const char *suspend_name[] = {"off", "ips", "ipc"};
static const char *policy_name[] = {"greedy", "cb"};

uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void sleep_until(uint64_t t)
{
    struct timespec ts = {(time_t)(t / 1000000000ull), (long)(t % 1000000000ull)};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR)
        ;
}

/* ---------- configuration ---------- */
static void defaults(void)
{
    cfg.size = 512ull << 20;
    cfg.dies = 2; /* Week 11 p.45: 2 TLC dies x 2 planes */
    cfg.planes = 2;
    cfg.multiplane = 1;
    cfg.pages_per_block = 64; /* 64 x 16 KB x 2 x 2 = 4 MB block (Week 12 p.6) */
    cfg.host_mbps = 400;      /* Week 11 p.30: HS400 */
    cfg.nand_mbps = 1600;     /* Week 11 p.42: 16 KB over the channel in 10 us */
    cfg.cache = 1;
    cfg.read_priority = 1;
    cfg.cmdq = 1;
    cfg.suspend = SUSP_OFF;
    cfg.time_scale = 1.0;
    cfg.op_pct = 7; /* Week 12 p.29: client SSD */
    cfg.gc_low = 2;
    cfg.gc_high = 8;
    cfg.gc_policy = GC_GREEDY;
    cfg.wl = 0;
    cfg.wl_gap = 50;
    cfg.cmt_kb = 0;
    strcpy(cfg.save, "/tmp/emmcsim.img");
    strcpy(cfg.ctl, "/tmp/emmcsim.ctl");
}

static int emmc_config(const char *key, const char *value);

static int load_conf(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        nbdkit_error("conf=%s: %m", path);
        return -1;
    }
    char line[512];
    int rc = 0;
    while (rc == 0 && fgets(line, sizeof line, f)) {
        char *h = strchr(line, '#');
        if (h) {
            *h = 0;
        }
        char *k = line;
        while (*k == ' ' || *k == '\t') {
            k++;
        }
        char *eq = strchr(k, '=');
        if (!eq) {
            continue;
        }
        *eq = 0;
        char *v = eq + 1, *e = k + strlen(k);
        while (e > k && (e[-1] == ' ' || e[-1] == '\t')) {
            *--e = 0;
        }
        while (*v == ' ' || *v == '\t') {
            v++;
        }
        e = v + strlen(v);
        while (e > v && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\n' || e[-1] == '\r')) {
            *--e = 0;
        }
        if (*k) {
            rc = emmc_config(k, v);
        }
    }
    fclose(f);
    return rc;
}

static int emmc_config(const char *key, const char *value)
{
    char *end;
    double d = strtod(value, &end);
    int isnum = end != value && *end == 0;
#define NUM(name)                                                                                  \
    (strcmp(key, name) == 0 && (isnum || (nbdkit_error("%s=%s: not a number", key, value), 0)))
    if (strcmp(key, "conf") == 0) {
        snprintf(cfg.conf, sizeof cfg.conf, "%s", value);
        return load_conf(value);
    } else if (strcmp(key, "size") == 0) {
        int64_t s = nbdkit_parse_size(value);
        if (s <= 0) {
            return -1;
        }
        cfg.size = (uint64_t)s;
    } else if (NUM("dies")) {
        cfg.dies = (int)d;
    } else if (NUM("planes")) {
        cfg.planes = (int)d;
    } else if (NUM("multiplane")) {
        cfg.multiplane = (int)d;
    } else if (NUM("page_kb")) {
        raw.page_kb = (uint64_t)d;
    } else if (NUM("pages_per_block")) {
        cfg.pages_per_block = (uint32_t)d;
    } else if (NUM("t_r_us")) {
        raw.t_r = d;
    } else if (NUM("t_prog_us")) {
        raw.t_prog = d;
    } else if (NUM("t_bers_us")) {
        raw.t_bers = d;
    } else if (NUM("host_mbps")) {
        cfg.host_mbps = (uint32_t)d;
    } else if (NUM("nand_mbps")) {
        cfg.nand_mbps = (uint32_t)d;
    } else if (NUM("t_cmd_us")) {
        raw.t_cmd = d;
    } else if (NUM("buffer_kb")) {
        raw.buffer_kb = (uint64_t)d;
    } else if (NUM("cache")) {
        cfg.cache = (int)d;
    } else if (NUM("read_priority")) {
        cfg.read_priority = (int)d;
    } else if (NUM("cmdq")) {
        cfg.cmdq = (int)d;
    } else if (NUM("suspend_phase_us")) {
        raw.phase = d;
    } else if (NUM("suspend_max")) {
        cfg.suspend_max = (uint32_t)d;
    } else if (NUM("time_scale")) {
        cfg.time_scale = d;
    } else if (NUM("op_pct")) {
        cfg.op_pct = d;
    } else if (NUM("gc_low")) {
        cfg.gc_low = (int)d;
    } else if (NUM("gc_high")) {
        cfg.gc_high = (int)d;
    } else if (NUM("bg_idle_ms")) {
        raw.bg_idle_ms = d;
    } else if (NUM("wl")) {
        cfg.wl = (int)d;
    } else if (NUM("gc_builtin")) {
        cfg.gc_builtin = (int)d;
    } else if (NUM("wl_gap")) {
        cfg.wl_gap = (uint32_t)d;
    } else if (NUM("cmt_kb")) {
        cfg.cmt_kb = (uint32_t)d;
    } else if (strcmp(key, "suspend") == 0) {
        int i;
        for (i = 0; i < 3 && strcasecmp(value, suspend_name[i]); i++)
            ;
        if (i == 3) {
            nbdkit_error("suspend=%s: use off, ips or ipc", value);
            return -1;
        }
        cfg.suspend = i;
    } else if (strcmp(key, "gc_policy") == 0) {
        int i;
        for (i = 0; i < 2 && strcasecmp(value, policy_name[i]); i++)
            ;
        if (i == 2) {
            nbdkit_error("gc_policy=%s: use greedy or cb", value);
            return -1;
        }
        cfg.gc_policy = i;
    } else if (strcmp(key, "image") == 0) {
        snprintf(cfg.image, sizeof cfg.image, "%s", value);
    } else if (strcmp(key, "save") == 0) {
        snprintf(cfg.save, sizeof cfg.save, "%s", value);
    } else if (strcmp(key, "ctl") == 0) {
        snprintf(cfg.ctl, sizeof cfg.ctl, "%s", value);
    } else {
        nbdkit_error("unknown key %s", key);
        return -1;
    }
#undef NUM
    return 0;
}

static uint64_t us(double v)
{
    return (uint64_t)(v * 1000.0 * cfg.time_scale + 0.5);
}

static void set_times(void)
{
    cfg.t_r = us(raw.t_r);
    cfg.t_prog = us(raw.t_prog);
    cfg.t_bers = us(raw.t_bers);
    cfg.t_cmd = us(raw.t_cmd);
    cfg.suspend_phase = us(raw.phase);
    cfg.bg_idle = us(raw.bg_idle_ms * 1000.0);
}

static int emmc_config_complete(void)
{
    cfg.page = (uint32_t)(raw.page_kb * 1024);
    if (cfg.time_scale < 0) {
        nbdkit_error("time_scale must be >= 0");
        return -1;
    }
    set_times();

    if (cfg.dies < 1 || cfg.dies > MAX_DIES) {
        nbdkit_error("dies must be 1..%d", MAX_DIES);
        return -1;
    }
    if (cfg.planes < 1 || cfg.planes > MAX_PLANES) {
        nbdkit_error("planes must be 1..%d", MAX_PLANES);
        return -1;
    }
    if (cfg.page < BLK || cfg.page % BLK) {
        nbdkit_error("page_kb must be a multiple of 4");
        return -1;
    }
    if (raw.buffer_kb * 1024 < cfg.page || (raw.buffer_kb * 1024) % cfg.page) {
        nbdkit_error("buffer_kb must be a multiple of page_kb");
        return -1;
    }
    cfg.buffer_slots = (uint32_t)(raw.buffer_kb * 1024 / cfg.page);
    if (!cfg.host_mbps || !cfg.nand_mbps) {
        nbdkit_error("bandwidth must be > 0");
        return -1;
    }
    if (cfg.suspend && !cfg.suspend_phase && cfg.time_scale > 0) {
        nbdkit_error("suspend_phase_us must be > 0");
        return -1;
    }

    cfg.upp = cfg.page / BLK;
    cfg.pages_per_blk = cfg.pages_per_block * (uint32_t)cfg.dies * (uint32_t)cfg.planes;
    cfg.units_per_blk = cfg.pages_per_blk * cfg.upp;
    uint64_t blk_bytes = (uint64_t)cfg.units_per_blk * BLK;
    if (cfg.size % blk_bytes) {
        nbdkit_error("size must be a multiple of the block size (%lu KB)",
                     (unsigned long)(blk_bytes >> 10));
        return -1;
    }
    uint64_t exported = cfg.size / blk_bytes;
    uint64_t spare = (uint64_t)(exported * cfg.op_pct / 100.0 + 0.5);
    cfg.nblk = (uint32_t)(exported + spare);
    cfg.lpns = cfg.size / BLK;
    if (cfg.gc_low < 2) {
        nbdkit_error("gc_low must be >= 2");
        return -1;
    }
    if (cfg.gc_high <= cfg.gc_low) {
        cfg.gc_high = cfg.gc_low + 1;
    }
    if (spare < (uint64_t)cfg.gc_low + 3) {
        nbdkit_error("op_pct too small: %lu spare blocks, need at least gc_low + 3",
                     (unsigned long)spare);
        return -1;
    }
    if ((uint64_t)cfg.nblk * cfg.units_per_blk >= LOST) {
        nbdkit_error("device too large");
        return -1;
    }

    if (store_init() || ftl_init() || model_init()) {
        return -1;
    }
    if (cfg.image[0] && store_load(cfg.image) < 0) {
        nbdkit_error("image=%s: cannot load", cfg.image);
        return -1;
    }
    return 0;
}

static void start_ctl(void);
#include <nbdkit-version.h>
#if NBDKIT_VERSION_MAJOR > 1 || NBDKIT_VERSION_MINOR >= 30
#define HAVE_AFTER_FORK 1
/* nbdkit has finished setting up stdin/stdout and forking: safe to add a thread. */
static int emmc_after_fork(void)
{
    start_ctl();
    return 0;
}
#endif

static void print_conf(FILE *f)
{
    fprintf(f,
            "size=%lu\ndies=%d\nplanes=%d\nmultiplane=%d\npage_kb=%lu\npages_per_block=%u\n",
            (unsigned long)cfg.size,
            cfg.dies,
            cfg.planes,
            cfg.multiplane,
            (unsigned long)raw.page_kb,
            cfg.pages_per_block);
    fprintf(f, "t_r_us=%g\nt_prog_us=%g\nt_bers_us=%g\n", raw.t_r, raw.t_prog, raw.t_bers);
    fprintf(f,
            "host_mbps=%u\nnand_mbps=%u\nt_cmd_us=%g\nbuffer_kb=%lu\ncache=%d\nread_priority=%"
            "d\ncmdq=%d\n",
            cfg.host_mbps,
            cfg.nand_mbps,
            raw.t_cmd,
            (unsigned long)raw.buffer_kb,
            cfg.cache,
            cfg.read_priority,
            cfg.cmdq);
    fprintf(f,
            "suspend=%s\nsuspend_phase_us=%g\nsuspend_max=%u\ntime_scale=%g\n",
            suspend_name[cfg.suspend],
            raw.phase,
            cfg.suspend_max,
            cfg.time_scale);
    fprintf(f,
            "op_pct=%g\ngc_low=%d\ngc_high=%d\nbg_idle_ms=%g\ngc_policy=%s\nwl=%d\nwl_gap=%u\ncmt_"
            "kb=%u\ngc_builtin=%d\n",
            cfg.op_pct,
            cfg.gc_low,
            cfg.gc_high,
            raw.bg_idle_ms,
            policy_name[cfg.gc_policy],
            cfg.wl,
            cfg.wl_gap,
            cfg.cmt_kb,
            cfg.gc_builtin);
    fprintf(f,
            "block_kb=%lu\nblocks=%u\nexported_blocks=%lu\n",
            (unsigned long)cfg.units_per_blk * BLK / 1024,
            cfg.nblk,
            (unsigned long)(cfg.lpns / cfg.units_per_blk));
}

/* ---------- control socket ---------- */
static void handle(int fd)
{
    char cmd[128] = "";
    ssize_t n = read(fd, cmd, sizeof cmd - 1);
    if (n <= 0) {
        return;
    }
    cmd[n] = 0;
    cmd[strcspn(cmd, "\r\n")] = 0;
    FILE *f = fdopen(dup(fd), "w");
    if (!f) {
        return;
    }
    pthread_mutex_lock(&dev_lock);
    if (strcmp(cmd, "stat") == 0) {
        model_stat(f, 0);
    } else if (strcmp(cmd, "stat raw") == 0) {
        model_stat(f, 1);
    } else if (strcmp(cmd, "reset") == 0) {
        model_reset_stats();
        fprintf(f, "counters reset\n");
    } else if (strcmp(cmd, "trace") == 0) {
        model_trace(f, 0);
    } else if (strcmp(cmd, "trace clear") == 0) {
        model_trace(f, 1);
    } else if (strcmp(cmd, "conf") == 0) {
        print_conf(f);
    } else if (strcmp(cmd, "health") == 0) {
        model_health(f);
    } else if (strcmp(cmd, "blocks") == 0) {
        model_idle();
        ftl_dump_blocks(f);
    } else if (strncmp(cmd, "timing ", 7) == 0) {
        double ts = strtod(cmd + 7, NULL);
        if (ts < 0) {
            fprintf(f, "time_scale must be >= 0\n");
        } else {
            model_idle();
            cfg.time_scale = ts;
            set_times();
            fprintf(f, "time_scale=%g\n", ts);
        }
    } else if (strcmp(cmd, "powercut") == 0) {
        if (dev_dead) {
            fprintf(f, "already powered off\n");
        } else {
            model_powercut();
            int rc = store_save(cfg.save);
            dev_dead = 1;
            fprintf(f,
                    rc ? "power cut, saving %s failed: %s\n"
                       : "power cut: data on NAND saved to %s\n",
                    cfg.save,
                    rc ? strerror(-rc) : "");
        }
    } else {
        fprintf(f, "unknown command: %s\n", cmd);
    }
    pthread_mutex_unlock(&dev_lock);
    fclose(f);
}

static void *ctl_thread(void *arg)
{
    int ls = (int)(intptr_t)arg;
    for (;;) {
        int fd = accept(ls, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        handle(fd);
        close(fd);
    }
    return NULL;
}

/* The control thread must live in the process that serves requests, and must
 * not start while nbdkit is still reopening stdin/stdout on /dev/null.
 * Started in .after_fork (nbdkit >= 1.30), otherwise at the first .open. */
static pid_t ctl_pid;
static pthread_mutex_t ctl_mu = PTHREAD_MUTEX_INITIALIZER;

static void start_ctl(void)
{
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "%s", cfg.ctl);
    int ls = socket(AF_UNIX, SOCK_STREAM, 0);
    unlink(cfg.ctl);
    if (ls < 0 || bind(ls, (struct sockaddr *)&a, sizeof a) < 0 || listen(ls, 8) < 0) {
        nbdkit_error("control socket %s: %m", cfg.ctl);
        return;
    }
    chmod(cfg.ctl, 0666);
    ctl_pid = getpid();
    pthread_t t;
    pthread_create(&t, NULL, ctl_thread, (void *)(intptr_t)ls);
    pthread_detach(t);
}

/* ---------- nbdkit callbacks ---------- */
static void low_timer_slack(void) /* default 50 us slack would blur 10 us transfers */
{
    static __thread int done;
    if (!done) {
        prctl(PR_SET_TIMERSLACK, 1UL, 0, 0, 0);
        done = 1;
    }
}

static void *emmc_open(int readonly)
{
    (void)readonly;
    pthread_mutex_lock(&ctl_mu);
    if (ctl_pid != getpid()) {
        start_ctl();
    }
    pthread_mutex_unlock(&ctl_mu);
    return NBDKIT_HANDLE_NOT_NEEDED;
}

static int64_t emmc_get_size(void *h)
{
    (void)h;
    return (int64_t)cfg.size;
}
static int emmc_can_flush(void *h)
{
    (void)h;
    return cfg.cache;
}
static int emmc_can_fua(void *h)
{
    (void)h;
    return cfg.cache ? NBDKIT_FUA_NATIVE : NBDKIT_FUA_NONE;
}
static int emmc_can_trim(void *h)
{
    (void)h;
    return 1;
}
static int emmc_is_rotational(void *h)
{
    (void)h;
    return 0;
}

static int dead(void)
{
    nbdkit_set_error(EIO);
    return -1;
}

/* cmdq=0: the device runs one command at a time, like an eMMC without command queueing.
 * Every request enters the host queue (hostq.h). When the device is free, the policy in
 * hostq.c picks the next request and how many bytes of it run now. A request holds the
 * device until its part completes (its sleep included). The rest of a split request enters
 * the queue again. Queue waits are counted in cmd_wait and hq_*. */
#define HQ_SLOTS 256
struct hq_slot {
    struct hq_req r; /* first member: a pointer to r is a pointer to the slot */
    pthread_cond_t cv;
    int used, inq, granted;
    uint32_t grant;
    uint64_t seq, wait; /* order of entry, total queue wait of this request (ns) */
    uint64_t t_queued;  /* ns */
};
static struct hq_slot hq_pool[HQ_SLOTS];
static pthread_mutex_t hq_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t hq_free_cv = PTHREAD_COND_INITIALIZER;
static int hq_running, hq_nwait;
static uint64_t hq_seq;

static int hq_is_waiting(const struct hq_req *r)
{
    uintptr_t p = (uintptr_t)r, b = (uintptr_t)hq_pool;
    if (!r || p < b || p >= b + sizeof hq_pool || (p - b) % sizeof(struct hq_slot)) {
        return 0;
    }
    const struct hq_slot *s = (const struct hq_slot *)r;
    return s->used && s->inq;
}

static void hq_dispatch_locked(void)
{
    if (hq_running || hq_nwait == 0) {
        return;
    }
    uint64_t now = now_ns();
    uint32_t bytes = 0;
    struct hq_req *r = hq_next(now / 1000, &bytes);
    struct hq_slot *s = (struct hq_slot *)r;
    int ok = hq_is_waiting(r);
    if (ok && r->op != HQ_FLUSH) {
        ok = bytes > 0 && bytes <= r->len && (bytes == r->len || bytes % 4096 == 0);
    }
    if (!ok) { /* run the oldest waiting request whole */
        s = NULL;
        for (int i = 0; i < HQ_SLOTS; i++) {
            if (hq_pool[i].used && hq_pool[i].inq && (!s || hq_pool[i].seq < s->seq)) {
                s = &hq_pool[i];
            }
        }
        bytes = s->r.len;
    }
    if (s->r.op == HQ_FLUSH) {
        bytes = 0;
    }
    uint64_t w = now - s->t_queued;
    int op = s->r.op;
    s->inq = 0;
    hq_nwait--;
    hq_running = 1;
    s->granted = 1;
    s->grant = bytes;
    s->wait += w;
    pthread_mutex_lock(&dev_lock);
    if (!ok) {
        st.hq_bad++;
    }
    st.hq_parts[op]++;
    st.hq_wait[op] += w;
    if (w > st.hq_wait_max[op]) {
        st.hq_wait_max[op] = w;
    }
    if (op == HQ_WRITE) {
        model_lat(LAT_QWRITE, w);
    }
    st.cmd_wait += w;
    if (op == HQ_READ) {
        st.cmd_wait_read += w;
    }
    if (w > st.cmd_wait_max) {
        st.cmd_wait_max = w;
    }
    pthread_mutex_unlock(&dev_lock);
    pthread_cond_signal(&s->cv);
}

/* s enters the queue (again); returns with the hq lock released once s may run */
static void hq_enter_locked(struct hq_slot *s)
{
    s->t_queued = now_ns();
    s->r.queued_us = s->t_queued / 1000;
    s->inq = 1;
    s->granted = 0;
    s->seq = hq_seq++;
    /* hq_mu protects the queue. The stats are also read/reset by the control thread. */
    ++hq_nwait;
    pthread_mutex_lock(&dev_lock);
    if (hq_nwait > (int)st.hq_maxq) {
        st.hq_maxq = (uint64_t)hq_nwait;
    }
    pthread_mutex_unlock(&dev_lock);
    hq_add(&s->r, s->r.queued_us);
    hq_dispatch_locked();
    while (!s->granted) {
        pthread_cond_wait(&s->cv, &hq_mu);
    }
    pthread_mutex_unlock(&hq_mu);
}

/* returns NULL with cmdq=1 (no queue) */
static struct hq_slot *hq_begin(int op, uint64_t off, uint32_t len)
{
    if (cfg.cmdq) {
        return NULL;
    }
    pthread_mutex_lock(&hq_mu);
    struct hq_slot *s = NULL;
    for (;;) {
        for (int i = 0; i < HQ_SLOTS && !s; i++) {
            if (!hq_pool[i].used) {
                s = &hq_pool[i];
            }
        }
        if (s) {
            break;
        }
        pthread_cond_wait(&hq_free_cv, &hq_mu);
    }
    s->used = 1;
    s->wait = 0;
    memset(&s->r, 0, sizeof s->r);
    s->r.op = op;
    s->r.off = off;
    s->r.len = s->r.total = len;
    s->r.arrive_us = now_ns() / 1000;
    hq_enter_locked(s);
    return s;
}

/* a part of done bytes ended with rc. Returns 1 if s may run its next part (s->grant). */
static int hq_part_done(struct hq_slot *s, uint32_t done, int rc)
{
    pthread_mutex_lock(&hq_mu);
    s->r.off += done;
    s->r.len -= done;
    s->r.parts++;
    hq_running = 0;
    if (rc == 0 && s->r.len > 0) {
        hq_enter_locked(s);
        return 1;
    }
    int op = s->r.op;
    pthread_mutex_lock(&dev_lock);
    st.hq_reqs[op]++;
    if (s->r.parts > 1) {
        st.hq_split[op]++;
    }
    if (op == HQ_READ) {
        model_lat(LAT_QREAD, s->wait);
    }
    pthread_mutex_unlock(&dev_lock);
    s->used = 0;
    pthread_cond_signal(&hq_free_cv);
    hq_dispatch_locked();
    pthread_mutex_unlock(&hq_mu);
    return 0;
}

/* Wait until every program in w has ended. A suspended read can push a
 * program back, so check again after each wake-up. */
static int wait_programs(const struct waitref *w, int nw)
{
    for (;;) {
        pthread_mutex_lock(&dev_lock);
        uint64_t e = dev_dead ? 0 : model_wait_end(w, nw);
        int gone = dev_dead;
        pthread_mutex_unlock(&dev_lock);
        if (gone) {
            return dead();
        }
        if (!e) {
            return 0;
        }
        sleep_until(e);
    }
}

static int do_pread(void *h, void *buf, uint32_t count, uint64_t offset, uint32_t flags)
{
    (void)h;
    (void)flags;
    low_timer_slack();
    pthread_mutex_lock(&dev_lock);
    if (dev_dead) {
        pthread_mutex_unlock(&dev_lock);
        return dead();
    }
    uint64_t done = model_read(offset, count, buf);
    pthread_mutex_unlock(&dev_lock);
    sleep_until(done);
    return 0;
}

/* FLUSH, and writes that must reach NAND: latency is known only at the end. */
static int finish_sync(uint64_t t0, int kind, const struct waitref *w, int nw)
{
    int rc = wait_programs(w, nw);
    pthread_mutex_lock(&dev_lock);
    model_lat(kind, now_ns() - t0);
    pthread_mutex_unlock(&dev_lock);
    return rc;
}

static int do_pwrite(void *h, const void *buf, uint32_t count, uint64_t offset, uint32_t flags)
{
    (void)h;
    low_timer_slack();
    struct waitref w[MAX_WAIT];
    int nw = 0, sync = (flags & NBDKIT_FLAG_FUA) || !cfg.cache;
    uint64_t t0 = now_ns();
    pthread_mutex_lock(&dev_lock);
    if (dev_dead) {
        pthread_mutex_unlock(&dev_lock);
        return dead();
    }
    uint64_t done = model_write(offset, count, buf, (flags & NBDKIT_FLAG_FUA) != 0, w, &nw);
    pthread_mutex_unlock(&dev_lock);
    sleep_until(done);
    return sync ? finish_sync(t0, LAT_WRITE, w, nw) : 0;
}

static int do_flush(void *h, uint32_t flags)
{
    (void)h;
    (void)flags;
    low_timer_slack();
    struct waitref w[MAX_WAIT];
    int nw = 0;
    pthread_mutex_lock(&dev_lock);
    if (dev_dead) {
        pthread_mutex_unlock(&dev_lock);
        return dead();
    }
    uint64_t t0 = now_ns();
    uint64_t done = model_flush(w, &nw);
    pthread_mutex_unlock(&dev_lock);
    sleep_until(done);
    return finish_sync(t0, LAT_FLUSH, w, nw);
}

/* TRIM / DISCARD: the FTL forgets the units (lecture p.29, p.68). */
static int do_trim(void *h, uint32_t count, uint64_t offset, uint32_t flags)
{
    (void)h;
    (void)flags;
    low_timer_slack();
    pthread_mutex_lock(&dev_lock);
    if (dev_dead) {
        pthread_mutex_unlock(&dev_lock);
        return dead();
    }
    uint64_t done = model_trim(offset, count);
    pthread_mutex_unlock(&dev_lock);
    sleep_until(done);
    return 0;
}

static int emmc_pread(void *h, void *buf, uint32_t count, uint64_t offset, uint32_t flags)
{
    struct hq_slot *s = hq_begin(HQ_READ, offset, count);
    if (!s) {
        return do_pread(h, buf, count, offset, flags);
    }
    uint32_t pos = 0;
    int rc;
    do {
        uint32_t b = s->grant;
        rc = do_pread(h, (char *)buf + pos, b, offset + pos, flags);
        pos += b;
    } while (hq_part_done(s, s->grant, rc));
    return rc;
}

static int emmc_pwrite(void *h, const void *buf, uint32_t count, uint64_t offset, uint32_t flags)
{
    struct hq_slot *s = hq_begin(HQ_WRITE, offset, count);
    if (!s) {
        return do_pwrite(h, buf, count, offset, flags);
    }
    uint32_t pos = 0;
    int rc;
    do {
        uint32_t b = s->grant;
        rc = do_pwrite(h, (const char *)buf + pos, b, offset + pos, flags);
        pos += b;
    } while (hq_part_done(s, s->grant, rc));
    return rc;
}

static int emmc_flush(void *h, uint32_t flags)
{
    struct hq_slot *s = hq_begin(HQ_FLUSH, 0, 0);
    int rc = do_flush(h, flags);
    if (s) {
        hq_part_done(s, 0, rc);
    }
    return rc;
}

static int emmc_trim(void *h, uint32_t count, uint64_t offset, uint32_t flags)
{
    struct hq_slot *s = hq_begin(HQ_TRIM, offset, count);
    if (!s) {
        return do_trim(h, count, offset, flags);
    }
    uint32_t pos = 0;
    int rc;
    do {
        uint32_t b = s->grant;
        rc = do_trim(h, b, offset + pos, flags);
        pos += b;
    } while (hq_part_done(s, s->grant, rc));
    return rc;
}

static void emmc_load(void)
{
    defaults();
    for (int i = 0; i < HQ_SLOTS; i++) {
        pthread_cond_init(&hq_pool[i].cv, NULL);
    }
    hq_init();
}

static void emmc_unload(void)
{
    if (cfg.ctl[0]) {
        unlink(cfg.ctl);
    }
}

static void emmc_dump_plugin(void)
{
    print_conf(stdout);
}

static struct nbdkit_plugin plugin = {
    .name = "emmcsim",
    .version = "12.1",
    .longname = "eMMC model with a GC FTL for the Week 14 lab",
    .config_help = "conf=FILE and key=value (see conf/tv.conf)",
    .load = emmc_load,
    .unload = emmc_unload,
    .config = emmc_config,
    .config_complete = emmc_config_complete,
#ifdef HAVE_AFTER_FORK
    .after_fork = emmc_after_fork,
#endif
    .dump_plugin = emmc_dump_plugin,
    .open = emmc_open,
    .get_size = emmc_get_size,
    .can_flush = emmc_can_flush,
    .can_fua = emmc_can_fua,
    .can_trim = emmc_can_trim,
    .is_rotational = emmc_is_rotational,
    .pread = emmc_pread,
    .pwrite = emmc_pwrite,
    .flush = emmc_flush,
    .trim = emmc_trim,
};

NBDKIT_REGISTER_PLUGIN(plugin)
