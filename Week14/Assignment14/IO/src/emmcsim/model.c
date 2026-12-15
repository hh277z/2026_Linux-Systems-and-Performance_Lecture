/*
 * model.c: when does each request finish?
 *
 * Resources (Week 11 lecture):
 *   host bus      one 8-bit half-duplex eMMC bus, shared by reads and writes
 *   NAND channel  one channel from the controller to the dies
 *   dies          each die runs one operation at a time (read, program, erase)
 *
 * Every request thread takes dev_lock, reserves time on the resources it
 * needs, and gets back the time its request completes. It then sleeps until
 * that time (sleep_until in emmcsim.c). There is no background thread: work
 * that "happens later" (a program, an erase, idle GC) is reserved in time.
 *
 * A die keeps its reservations in a list ordered by time. Reads can go ahead
 * of queued programs (read_priority) and can pause a running program or erase
 * (suspend=ips|ipc). When that happens the later reservations move back.
 *
 * Host writes: host bus -> SRAM buffer slot (16 KB) -> sealed page -> FTL picks
 * the physical page -> NAND channel -> die page register -> program.
 * A write completes when its data is in SRAM. Data becomes durable when its
 * program ends; only then does the map point to it (ftl_commit).
 *
 * FTL-internal work (GC copies, erases, translation pages) is reserved through
 * nand_read_unit, nand_write_unit and nand_erase_block, starting at ftl_t.
 * Foreground GC runs inside a host write and pushes that write's program back.
 * Background GC runs in idle time that already passed when the next request
 * (or emmcctl) arrives: it is reserved from the start of the idle period.
 *
 * time_scale = 0 turns every duration into 0: requests finish at once and only
 * the counters (WAF, GC, CMT) matter. Use it for long write-amplification runs.
 */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "emmc.h"

enum { SRC_HOST, SRC_GC, SRC_MAP };

struct op {
    uint64_t id, start, end;
    uint64_t gap; /* time this op was paused by suspensions */
    uint8_t kind, src;
    uint16_t nsusp;
    struct op *next;
};

struct page {          /* one NAND page on its way to a die */
    uint64_t op;       /* program op id, 0 = waiting for the other planes */
    uint64_t xfer_end; /* data is in the die's page register */
    uint32_t psa;      /* first unit of the page */
    int die, stream;
    uint32_t fill;
    struct ver *vers, *last; /* host versions, in unit order */
    struct page *next;
};

struct die {
    struct op *head, *tail; /* reservations, ordered by time */
    struct op *susp_op;     /* op paused by the current suspension window */
    uint64_t susp_until;
    uint64_t prog_end; /* end of the last program: page register free */
    struct page *wait[NSTREAM][MAX_PLANES];
    int nwait[NSTREAM];
};

struct slot {
    struct page *pg;
    uint64_t free_at;
};

struct iv {
    uint64_t s, e;
    struct iv *next;
};
struct res {
    struct iv *head;
};

static struct die die[MAX_DIES];
static struct slot *slot;
static uint32_t cur_slot;
static struct res bus, chan;
static uint64_t op_seq, gseq, last_done;
static struct page *inflight, *inflight_tail; /* sealed pages, program not ended */
static struct {
    uint32_t psa, n;
    uint64_t ready;
} ibuf[NSTREAM]; /* internal page being filled */
static uint64_t gc_read_page = UINT64_MAX, gc_read_end;

uint64_t ftl_t, ftl_work_end;
int ftl_in_gc;

/* ---------- trace: finished die operations and host requests ---------- */
enum { EV_HREAD = 10, EV_HWRITE, EV_HFLUSH, EV_HTRIM };
struct ev {
    uint64_t t0, t1;
    int16_t die;
    uint8_t kind, src;
    uint32_t aux;
};
#define TRACE_N (1u << 18)
static struct ev *trace;
static uint64_t trace_n, trace_t0;

static void trace_add(int kind, int d, uint64_t t0, uint64_t t1, uint32_t aux, int src)
{
    if (!trace || trace_n >= TRACE_N || cfg.time_scale == 0) {
        return;
    }
    trace[trace_n++] = (struct ev){t0, t1, (int16_t)d, (uint8_t)kind, (uint8_t)src, aux};
}

/* ---------- small helpers ---------- */
static uint64_t max64(uint64_t a, uint64_t b)
{
    return a > b ? a : b;
}

static uint64_t xfer_ns(uint64_t bytes, uint32_t mbps) /* 1 byte at 1 MB/s = 1000 ns */
{
    return (uint64_t)((double)bytes * 1000.0 / mbps * cfg.time_scale + 0.5);
}

static uint64_t res_reserve(struct res *r, uint64_t t, uint64_t d)
{
    if (d == 0) {
        return t;
    }
    struct iv **pp = &r->head;
    while (*pp && (*pp)->e <= t) {
        pp = &(*pp)->next;
    }
    while (*pp && (*pp)->s < t + d) { /* overlaps: try after it */
        t = (*pp)->e;
        pp = &(*pp)->next;
    }
    struct iv *n = malloc(sizeof *n);
    n->s = t;
    n->e = t + d;
    n->next = *pp;
    *pp = n;
    return t + d;
}

static void res_prune(struct res *r, uint64_t now)
{
    while (r->head && r->head->e <= now) {
        struct iv *n = r->head->next;
        free(r->head);
        r->head = n;
    }
}

static uint64_t bus_xfer(uint64_t t, uint64_t ns)
{
    st.bus_busy += ns;
    return res_reserve(&bus, t, ns);
}

static uint64_t chan_xfer(uint64_t t, uint64_t bytes)
{
    uint64_t ns = xfer_ns(bytes, cfg.nand_mbps);
    st.chan_busy += ns;
    return res_reserve(&chan, t, ns);
}

static int internal_src(void)
{
    return ftl_in_gc ? SRC_GC : SRC_MAP;
}
static void prune(uint64_t now);

/* ---------- die reservations ---------- */
static struct op *op_new(int kind, uint64_t start, uint64_t dur, int src)
{
    struct op *o = calloc(1, sizeof *o);
    o->id = ++op_seq;
    o->kind = (uint8_t)kind;
    o->src = (uint8_t)src;
    o->start = start;
    o->end = start + dur;
    return o;
}

static void account(int d, int kind, uint64_t dur, int src)
{
    st.die_busy[d][kind] += dur;
    if (src == SRC_GC) {
        st.die_gc[d] += dur;
    }
}

/* End time of op id on die d, or 0 if it already finished and was removed. */
static uint64_t op_end(int d, uint64_t id)
{
    for (struct op *o = die[d].head; o; o = o->next) {
        if (o->id == id) {
            return o->end;
        }
    }
    return 0;
}

/* Ops after a moved op start no earlier than t. Order never changes. */
static void push_back_from(struct op *o, uint64_t t)
{
    for (; o; o = o->next) {
        if (o->start >= t) {
            break;
        }
        uint64_t d = t - o->start;
        o->start += d;
        o->end += d;
        t = o->end;
    }
}

static struct op *die_append(int d, int kind, uint64_t ready, uint64_t dur, int src)
{
    struct die *D = &die[d];
    struct op *o = op_new(kind, max64(ready, D->tail ? D->tail->end : 0), dur, src);
    if (D->tail) {
        D->tail->next = o;
    } else {
        D->head = o;
    }
    D->tail = o;
    account(d, kind, dur, src);
    return o;
}

static void insert_after(struct die *D, struct op *prev, struct op *o)
{
    if (prev) {
        o->next = prev->next;
        prev->next = o;
    } else {
        o->next = D->head;
        D->head = o;
    }
    if (D->tail == prev) {
        D->tail = o;
    }
}

/* Pause the running program/erase o so that a read of dur can run.
 * Returns the read's end time, or 0 if this op may not be paused. */
static uint64_t try_suspend(int d, struct op *o, uint64_t ready, uint64_t dur, int src)
{
    struct die *D = &die[d];
    uint64_t phase = cfg.suspend_phase, rs, extra;

    if (D->susp_op == o && ready < D->susp_until) { /* join the open window */
        rs = D->susp_until;
        extra = dur;
    } else {
        if (cfg.suspend_max && o->nsusp >= cfg.suspend_max) {
            return 0;
        }
        uint64_t done = ready - o->start - o->gap; /* work finished so far */
        if (cfg.suspend == SUSP_IPS) {             /* stop at the next phase boundary */
            uint64_t boundary = (done + phase - 1) / phase * phase;
            rs = o->start + o->gap + boundary;
            if (rs >= o->end) {
                return 0; /* finishes first: just wait */
            }
            extra = dur;
        } else { /* IPC: stop now, redo the phase */
            uint64_t lost = done % phase;
            rs = ready;
            extra = dur + lost;
            st.die_redo[d] += lost;
        }
        o->nsusp++;
        st.die_susp[d]++;
    }
    o->end += extra;
    o->gap += extra;
    D->susp_op = o;
    D->susp_until = rs + dur;
    push_back_from(o->next, o->end);
    account(d, OP_READ, dur, src);
    trace_add(OP_READ, d, rs, rs + dur, 1, src);
    return rs + dur;
}

/* Reserve a page read of dur on die d, ready at time ready. Returns its end. */
static uint64_t die_read(int d, uint64_t ready, uint64_t dur, int src)
{
    struct die *D = &die[d];
    if (!cfg.read_priority || dur == 0) {
        return die_append(d, OP_READ, ready, dur, src)->end;
    }
    struct op *prev = NULL, *cur = D->head;
    while (cur && cur->end <= ready) {
        prev = cur;
        cur = cur->next;
    }
    if (cur && cur->start <= ready) { /* something is running */
        if (cur->kind != OP_READ && cfg.suspend != SUSP_OFF) {
            uint64_t e = try_suspend(d, cur, ready, dur, src);
            if (e) {
                return e;
            }
        }
        prev = cur; /* wait for it to finish */
        cur = cur->next;
    }
    while (cur && cur->kind == OP_READ) {
        prev = cur;
        cur = cur->next;
    } /* reads keep their order */
    struct op *o = op_new(OP_READ, max64(ready, prev ? prev->end : 0), dur, src);
    insert_after(D, prev, o);
    push_back_from(o->next, o->end);
    account(d, OP_READ, dur, src);
    return o->end;
}

/* ---------- pages -> dies ---------- */
static int stream_src(int stream)
{
    return stream == S_HOST ? SRC_HOST : stream == S_GC ? SRC_GC : SRC_MAP;
}

static void die_program(int d, int stream)
{
    struct die *D = &die[d];
    int n = D->nwait[stream];
    uint64_t ready = 0;
    for (int i = 0; i < n; i++) {
        ready = max64(ready, D->wait[stream][i]->xfer_end);
    }
    struct op *o = die_append(d, OP_PROG, ready, cfg.t_prog, stream_src(stream));
    for (int i = 0; i < n; i++) {
        D->wait[stream][i]->op = o->id;
    }
    D->prog_end = o->end;
    D->nwait[stream] = 0;
    st.prog_ops++;
    st.pages_programmed += (uint64_t)n;
    if (stream != S_HOST) {
        ftl_work_end = max64(ftl_work_end, o->end);
    }
}

static void to_die(struct page *pg, int flushing)
{
    struct die *D = &die[pg->die];
    if (inflight_tail) {
        inflight_tail->next = pg;
    } else {
        inflight = pg;
    }
    inflight_tail = pg;
    D->wait[pg->stream][D->nwait[pg->stream]++] = pg;
    if (!cfg.multiplane || cfg.planes == 1 || flushing || D->nwait[pg->stream] == cfg.planes) {
        die_program(pg->die, pg->stream);
    }
}

/* The host page in slot s is full (or a flush needs it): the FTL picks where
 * it goes (and may run foreground GC first), then it crosses the channel. */
static void seal(struct slot *s, uint64_t t, int flushing)
{
    struct page *pg = s->pg;
    s->pg = NULL;
    st.pad_bytes += cfg.page - pg->fill;
    st.units_host += pg->fill / BLK;

    ftl_t = t;
    ftl_work_end = t;
    pg->psa = ftl_alloc_page(S_HOST);
    pg->die = ftl_die_of(pg->psa);
    pg->stream = S_HOST;
    struct die *D = &die[pg->die];
    pg->xfer_end = chan_xfer(max64(t, D->prog_end), cfg.page);
    s->free_at = pg->xfer_end; /* the slot is free once data left SRAM */
    to_die(pg, flushing);
}

/* ---------- FTL-internal NAND work ---------- */
uint64_t nand_read_unit(uint32_t psa, uint64_t ready)
{
    int d = ftl_die_of(psa);
    uint64_t page = psa / cfg.upp, e;
    if (ftl_in_gc && page == gc_read_page) {
        e = chan_xfer(gc_read_end, BLK); /* another unit of a page GC just read */
    } else {
        uint64_t re = die_read(d, ready, cfg.t_r, internal_src());
        e = chan_xfer(re, BLK);
        if (ftl_in_gc) {
            gc_read_page = page;
            gc_read_end = re;
        }
    }
    ftl_work_end = max64(ftl_work_end, e);
    return e;
}

static void program_internal(int stream)
{
    struct page *pg = calloc(1, sizeof *pg);
    pg->psa = ibuf[stream].psa;
    pg->stream = stream;
    pg->die = ftl_die_of(pg->psa);
    pg->fill = ibuf[stream].n * BLK;
    struct die *D = &die[pg->die];
    pg->xfer_end = chan_xfer(max64(ibuf[stream].ready, D->prog_end), pg->fill);
    ibuf[stream].n = 0;
    to_die(pg, 0);
}

void nand_write_unit(int stream, uint32_t psa, uint64_t ready)
{
    uint32_t first = psa - psa % cfg.upp;
    if (ibuf[stream].n && ibuf[stream].psa != first) {
        program_internal(stream);
    }
    if (!ibuf[stream].n) {
        ibuf[stream].psa = first;
        ibuf[stream].ready = 0;
    }
    ibuf[stream].n++;
    ibuf[stream].ready = max64(ibuf[stream].ready, ready);
    if (psa % cfg.upp == cfg.upp - 1) {
        program_internal(stream);
    }
}

void nand_kick(int stream)
{
    for (int d = 0; d < cfg.dies; d++) {
        if (die[d].nwait[stream]) {
            die_program(d, stream);
        }
    }
}

void nand_seal(int stream)
{
    if (ibuf[stream].n) {
        st.pad_bytes += (uint64_t)(cfg.upp - ibuf[stream].n) * BLK;
        program_internal(stream);
        ftl_pad_stream(stream);
    }
    nand_kick(stream);
}

/* Background GC can queue thousands of operations in one idle period. Work
 * that ended before t cannot delay anything that starts at t or later. */
void nand_prune(uint64_t t)
{
    prune(t);
    res_prune(&bus, t);
    res_prune(&chan, t);
}

void nand_erase_block(uint32_t b)
{
    (void)b; /* the block spans every die: one erase on each */
    for (int d = 0; d < cfg.dies; d++) {
        struct op *o = die_append(d, OP_ERASE, ftl_t, cfg.t_bers, internal_src());
        ftl_work_end = max64(ftl_work_end, o->end);
    }
}

/* ---------- housekeeping: finished programs become durable ---------- */
static void commit_done(uint64_t now)
{
    struct page **pp = &inflight, *prev = NULL;
    ftl_t = now;
    while (*pp) {
        struct page *pg = *pp;
        uint64_t e = pg->op ? op_end(pg->die, pg->op) : UINT64_MAX;
        if (pg->op && e <= now) { /* e == 0: op already removed, finished */
            uint32_t i = 0;
            for (struct ver *v = pg->vers, *n; v; v = n, i++) {
                n = v->next;
                store_commit(v, pg->psa + i);
            }
            if (pg->stream == S_HOST) {
                ftl_page_done(pg->psa);
            }
            *pp = pg->next;
            if (inflight_tail == pg) {
                inflight_tail = prev;
            }
            free(pg);
        } else {
            prev = pg;
            pp = &pg->next;
        }
    }
}

static void prune(uint64_t now)
{
    for (int d = 0; d < cfg.dies; d++) {
        struct die *D = &die[d];
        while (D->head && D->head->end <= now) {
            struct op *o = D->head;
            trace_add(o->kind, d, o->start, o->end, o->nsusp, o->src);
            D->head = o->next;
            if (D->tail == o) {
                D->tail = NULL;
            }
            if (D->susp_op == o) {
                D->susp_op = NULL;
            }
            free(o);
        }
    }
}

/* Background GC (like auto BKOPS, lecture p.69): if nothing has happened for
 * bg_idle, GC starts then and keeps going until the pool reaches gc_high or
 * until now, when the next request arrived. */
static void idle_gc(uint64_t now)
{
    if (!cfg.bg_idle || cfg.time_scale == 0 || ftl_free_blocks() >= cfg.gc_high) {
        return;
    }
    uint64_t idle = last_done;
    for (int d = 0; d < cfg.dies; d++) {
        if (die[d].tail) {
            idle = max64(idle, die[d].tail->end);
        }
    }
    if (now < idle + cfg.bg_idle) {
        return;
    }
    ftl_t = idle + cfg.bg_idle;
    ftl_work_end = ftl_t;
    ftl_idle_gc(now);
}

static void housekeeping(uint64_t now)
{
    commit_done(now);
    idle_gc(now);
    commit_done(now);
    prune(now);
    res_prune(&bus, now);
    res_prune(&chan, now);
}

void model_idle(void)
{
    housekeeping(now_ns());
}

static void finish(uint64_t done)
{
    last_done = max64(last_done, done);
}

/* Seal the partial host page, write back dirty map entries, start every
 * waiting program, and return, per die, the last program to wait for. */
static uint64_t flush_locked(uint64_t t, struct waitref *w, int *nw)
{
    struct slot *s = &slot[cur_slot];
    if (s->pg && s->pg->fill) {
        seal(s, t, 1);
        cur_slot = (cur_slot + 1) % cfg.buffer_slots;
    }
    ftl_t = t;
    ftl_work_end = t;
    dftl_flush();
    for (int d = 0; d < cfg.dies; d++) {
        for (int k = 0; k < NSTREAM; k++) {
            if (die[d].nwait[k]) {
                die_program(d, k);
            }
        }
    }

    uint64_t last[MAX_DIES] = {0}, end = t; /* programs on a die finish in order */
    for (struct page *pg = inflight; pg; pg = pg->next) {
        if (pg->op > last[pg->die]) {
            last[pg->die] = pg->op;
        }
    }
    *nw = 0;
    for (int d = 0; d < cfg.dies; d++) {
        if (last[d]) {
            w[(*nw)++] = (struct waitref){d, last[d]};
            end = max64(end, op_end(d, last[d]));
        }
    }
    return end;
}

/* ---------- requests ---------- */
int model_init(void)
{
    slot = calloc(cfg.buffer_slots, sizeof *slot);
    trace = calloc(TRACE_N, sizeof *trace);
    model_reset_stats();
    return slot && trace ? 0 : -1;
}

uint64_t model_read(uint64_t off, uint32_t len, void *buf)
{
    uint64_t now = now_ns();
    housekeeping(now);
    uint64_t t = bus_xfer(now, cfg.t_cmd), ready = t;
    uint64_t first = off / BLK, last = (off + len - 1) / BLK;
    int gdie = -1;
    uint64_t gkey = 0, gbytes = 0, gready = 0;

    for (uint64_t b = first; b <= last + 1; b++) {
        int pending = 0, d = -1;
        uint64_t key = 0, mready = t;
        if (b <= last) {
            const uint8_t *src = store_latest(b, &pending);
            uint32_t boff = b == first ? (uint32_t)(off % BLK) : 0;
            uint32_t bend = b == last ? (uint32_t)((off + len - 1) % BLK) + 1 : BLK;
            memcpy((uint8_t *)buf + (b * BLK + boff - off), src + boff, bend - boff);
            if (pending) {
                st.buffer_hits++;
                continue;
            } /* still in SRAM: no NAND read */
            uint32_t psa = ftl_lookup(b);
            if (psa >= LOST) {
                st.unmapped_reads++;
                continue;
            }
            ftl_t = t;
            mready = dftl_lookup(b, 0); /* CMT miss: translation page first */
            d = ftl_die_of(psa);
            key = psa / cfg.upp;
        }
        if (gdie >= 0 && (b > last || d != gdie || key != gkey)) { /* finish one NAND page */
            uint64_t re = die_read(gdie, gready, cfg.t_r, SRC_HOST);
            ready = max64(ready, chan_xfer(re, gbytes));
            st.page_reads++;
            gdie = -1;
        }
        if (b > last) {
            break;
        }
        if (gdie < 0) {
            gdie = d;
            gkey = key;
            gbytes = 0;
            gready = t;
        }
        gready = max64(gready, mready);
        gbytes += BLK;
    }
    uint64_t done = bus_xfer(ready, xfer_ns(len, cfg.host_mbps));
    st.host_reads++;
    st.bytes_read += len;
    model_lat(LAT_READ, done - now);
    trace_add(EV_HREAD, -1, now, done, len, SRC_HOST);
    finish(done);
    return done;
}

uint64_t model_write(uint64_t off, uint32_t len, const void *buf, int fua, struct waitref *w,
                     int *nw)
{
    uint64_t now = now_ns();
    housekeeping(now);
    uint64_t t = bus_xfer(now, cfg.t_cmd);
    const uint8_t *p = buf;
    *nw = 0;

    while (len) {
        uint64_t lba = off / BLK;
        uint32_t boff = (uint32_t)(off % BLK);
        uint32_t n = BLK - boff < len ? BLK - boff : len;
        struct slot *s = &slot[cur_slot];
        if (s->free_at > t) { /* SRAM full: wait for a free slot */
            st.slot_stall += s->free_at - t;
            t = s->free_at;
        }
        t = bus_xfer(t, xfer_ns(n, cfg.host_mbps));
        if (!s->pg) {
            s->pg = calloc(1, sizeof *s->pg);
        }
        struct ver *v = store_new_version(lba, p, boff, n, ++gseq);
        if (s->pg->last) {
            s->pg->last->next = v;
        } else {
            s->pg->vers = v;
        }
        s->pg->last = v;
        s->pg->fill += BLK;
        ftl_tick();
        if (s->pg->fill >= cfg.page) {
            seal(s, t, 0);
            cur_slot = (cur_slot + 1) % cfg.buffer_slots;
        }
        off += n;
        p += n;
        len -= n;
        st.bytes_written += n;
    }
    st.host_writes++;
    uint64_t done = t;
    if (fua || !cfg.cache) {
        if (fua) {
            st.host_fua++;
        }
        done = flush_locked(t, w, nw);
    } else {
        model_lat(LAT_WRITE, done - now);
    }
    trace_add(EV_HWRITE, -1, now, done, (uint32_t)(p - (const uint8_t *)buf), SRC_HOST);
    finish(done);
    return done;
}

uint64_t model_flush(struct waitref *w, int *nw)
{
    uint64_t now = now_ns();
    housekeeping(now);
    uint64_t t = bus_xfer(now, cfg.t_cmd);
    st.host_flushes++;
    uint64_t done = flush_locked(t, w, nw);
    trace_add(EV_HFLUSH, -1, now, done, 0, SRC_HOST);
    finish(done);
    return done;
}

/* TRIM (DISCARD on eMMC, lecture p.29, p.68): the lpns become unmapped, so GC
 * no longer copies them. Partial units at the edges are left alone. */
uint64_t model_trim(uint64_t off, uint32_t len)
{
    uint64_t now = now_ns();
    housekeeping(now);
    uint64_t t = bus_xfer(now, cfg.t_cmd);
    ftl_t = t;
    ftl_work_end = t;
    for (uint64_t b = (off + BLK - 1) / BLK; (b + 1) * BLK <= off + len; b++) {
        store_trim(b);
        ftl_trim(b, ++gseq);
    }
    st.host_trims++;
    uint64_t done = max64(t, ftl_work_end);
    trace_add(EV_HTRIM, -1, now, done, len, SRC_HOST);
    finish(done);
    return done;
}

/* Latest end among the ops in w, or 0 if all have finished. Programs can be
 * pushed back by suspended reads, so a waiter calls this again after waking. */
uint64_t model_wait_end(const struct waitref *w, int nw)
{
    uint64_t now = now_ns(), end = 0;
    housekeeping(now);
    for (int i = 0; i < nw; i++) {
        uint64_t e = op_end(w[i].die, w[i].op);
        if (e > now) {
            end = max64(end, e);
        }
    }
    return end;
}

/* Power is cut now: everything not yet on NAND is lost. */
void model_powercut(void)
{
    uint64_t now = now_ns();
    commit_done(now); /* programs that ended survive */
    for (struct page *pg = inflight, *n; pg; pg = n) {
        n = pg->next;
        for (struct ver *v = pg->vers, *vn; v; v = vn) {
            vn = v->next;
            free(v->data);
            free(v);
        }
        free(pg);
    }
    inflight = inflight_tail = NULL;
    for (uint32_t i = 0; i < cfg.buffer_slots; i++) {
        if (slot[i].pg) {
            for (struct ver *v = slot[i].pg->vers, *vn; v; v = vn) {
                vn = v->next;
                free(v->data);
                free(v);
            }
            free(slot[i].pg);
            slot[i].pg = NULL;
        }
    }
    for (int d = 0; d < cfg.dies; d++) {
        for (struct op *o = die[d].head, *n; o; o = n) {
            n = o->next;
            free(o);
        }
        memset(&die[d], 0, sizeof die[d]);
    }
    res_prune(&bus, UINT64_MAX);
    res_prune(&chan, UINT64_MAX);
    store_drop_all_pending();
}

/* ---------- stat and trace output ---------- */
#define LAT_FINE 8192
static uint64_t lat_index(uint64_t us)
{
    return us < LAT_FINE ? us : LAT_FINE + (us - LAT_FINE) / 64;
}
static uint64_t lat_value(uint64_t i)
{
    return i < LAT_FINE ? i : LAT_FINE + (i - LAT_FINE) * 64;
}

void model_lat(int kind, uint64_t ns)
{
    uint64_t i = lat_index(ns / 1000);
    st.lat[kind][i < LAT_N ? i : LAT_N - 1]++;
}

/* p-th percentile of a latency histogram, in us */
static uint64_t lat_pct(const uint32_t *h, double p, uint64_t *count)
{
    uint64_t n = 0, acc = 0;
    for (int i = 0; i < LAT_N; i++) {
        n += h[i];
    }
    *count = n;
    if (!n) {
        return 0;
    }
    uint64_t want = (uint64_t)(p / 100.0 * n + 0.5);
    if (want < 1) {
        want = 1;
    }
    for (int i = 0; i < LAT_N; i++) {
        acc += h[i];
        if (acc >= want) {
            return lat_value((uint64_t)i);
        }
    }
    return lat_value(LAT_N - 1);
}

static double lat_mean(const uint32_t *h)
{
    double n = 0, s = 0;
    for (int i = 0; i < LAT_N; i++) {
        n += h[i];
        s += (double)h[i] * lat_value((uint64_t)i);
    }
    return n ? s / n : 0;
}

void model_reset_stats(void)
{
    memset(&st, 0, sizeof st);
    st.t_reset = now_ns();
    trace_n = 0;
    trace_t0 = st.t_reset;
}

static double pct(uint64_t part, uint64_t whole)
{
    return whole ? 100.0 * part / whole : 0;
}

void model_stat(FILE *f, int raw)
{
    uint64_t now = now_ns();
    housekeeping(now);
    uint64_t el = now - st.t_reset;
    uint64_t nand_bytes = st.pages_programmed * cfg.page;
    if (raw) {
        fprintf(f, "elapsed_ns=%lu\ntime_scale=%g\n", (unsigned long)el, cfg.time_scale);
        fprintf(f,
                "host_reads=%lu\nhost_writes=%lu\nhost_flushes=%lu\nhost_fua=%lu\nhost_trims=%lu\n",
                (unsigned long)st.host_reads,
                (unsigned long)st.host_writes,
                (unsigned long)st.host_flushes,
                (unsigned long)st.host_fua,
                (unsigned long)st.host_trims);
        fprintf(f,
                "bytes_read=%lu\nbytes_written=%lu\n",
                (unsigned long)st.bytes_read,
                (unsigned long)st.bytes_written);
        fprintf(f,
                "page_reads=%lu\nbuffer_hits=%lu\nunmapped_reads=%lu\n",
                (unsigned long)st.page_reads,
                (unsigned long)st.buffer_hits,
                (unsigned long)st.unmapped_reads);
        fprintf(f,
                "prog_ops=%lu\npages_programmed=%lu\nnand_bytes=%lu\npad_bytes=%lu\n",
                (unsigned long)st.prog_ops,
                (unsigned long)st.pages_programmed,
                (unsigned long)nand_bytes,
                (unsigned long)st.pad_bytes);
        fprintf(f, "waf=%.4f\n", st.bytes_written ? (double)nand_bytes / st.bytes_written : 0.0);
        for (int d = 0; d < cfg.dies; d++) {
            fprintf(f,
                    "die%d_read_ns=%lu\ndie%d_prog_ns=%lu\ndie%d_erase_ns=%lu\ndie%d_gc_ns=%"
                    "lu\ndie%d_redo_ns=%lu\ndie%d_susp=%lu\n",
                    d,
                    (unsigned long)st.die_busy[d][OP_READ],
                    d,
                    (unsigned long)st.die_busy[d][OP_PROG],
                    d,
                    (unsigned long)st.die_busy[d][OP_ERASE],
                    d,
                    (unsigned long)st.die_gc[d],
                    d,
                    (unsigned long)st.die_redo[d],
                    d,
                    (unsigned long)st.die_susp[d]);
        }
        fprintf(f,
                "bus_busy_ns=%lu\nchan_busy_ns=%lu\nslot_stall_ns=%lu\n",
                (unsigned long)st.bus_busy,
                (unsigned long)st.chan_busy,
                (unsigned long)st.slot_stall);
        fprintf(f,
                "cmdq=%d\ncmd_wait_ns=%lu\ncmd_wait_read_ns=%lu\ncmd_wait_max_us=%lu\n",
                cfg.cmdq,
                (unsigned long)st.cmd_wait,
                (unsigned long)st.cmd_wait_read,
                (unsigned long)(st.cmd_wait_max / 1000));
        static const char *qn[] = {"read", "write", "flush", "trim"};
        fprintf(f,
                "hq_bad_picks=%lu\nhq_max_queue=%lu\n",
                (unsigned long)st.hq_bad,
                (unsigned long)st.hq_maxq);
        for (int k = 0; k < 4; k++) {
            fprintf(f,
                    "hq_%s_reqs=%lu\nhq_%s_parts=%lu\nhq_%s_split=%lu\nhq_%s_wait_mean_us=%.1f\nhq_"
                    "%s_wait_max_us=%lu\n",
                    qn[k],
                    (unsigned long)st.hq_reqs[k],
                    qn[k],
                    (unsigned long)st.hq_parts[k],
                    qn[k],
                    (unsigned long)st.hq_split[k],
                    qn[k],
                    st.hq_parts[k] ? st.hq_wait[k] / 1e3 / st.hq_parts[k] : 0.0,
                    qn[k],
                    (unsigned long)(st.hq_wait_max[k] / 1000));
        }
        {
            uint64_t n;
            fprintf(
                f,
                "hq_read_qwait_p50_us=%lu\nhq_read_qwait_p99_us=%lu\nhq_read_qwait_p999_us=%lu\n",
                (unsigned long)lat_pct(st.lat[LAT_QREAD], 50, &n),
                (unsigned long)lat_pct(st.lat[LAT_QREAD], 99, &n),
                (unsigned long)lat_pct(st.lat[LAT_QREAD], 99.9, &n));
            fprintf(f,
                    "hq_write_qwait_p99_us=%lu\n",
                    (unsigned long)lat_pct(st.lat[LAT_QWRITE], 99, &n));
        }
        static const char *ln[] = {"read", "write", "flush"};
        for (int k = 0; k < 3; k++) {
            uint64_t n;
            uint64_t p50 = lat_pct(st.lat[k], 50, &n), p99 = lat_pct(st.lat[k], 99, &n),
                     p999 = lat_pct(st.lat[k], 99.9, &n);
            fprintf(f,
                    "%s_lat_n=%lu\n%s_lat_mean_us=%.1f\n%s_lat_p50_us=%lu\n%s_lat_p99_us=%lu\n%s_"
                    "lat_p999_us=%lu\n",
                    ln[k],
                    (unsigned long)n,
                    ln[k],
                    lat_mean(st.lat[k]),
                    ln[k],
                    (unsigned long)p50,
                    ln[k],
                    (unsigned long)p99,
                    ln[k],
                    (unsigned long)p999);
        }
        ftl_stat(f, 1);
        return;
    }
    fprintf(f,
            "emmcsim  elapsed %.3f s since reset  dies %d x planes %d  page %u KB  block %u MB  "
            "time_scale %g\n",
            el / 1e9,
            cfg.dies,
            cfg.planes,
            cfg.page / 1024,
            cfg.units_per_blk * BLK >> 20,
            cfg.time_scale);
    fprintf(f,
            "host   read %lu req %.1f MB   write %lu req %.1f MB   flush %lu   fua %lu   trim %lu "
            "req\n",
            (unsigned long)st.host_reads,
            st.bytes_read / 1e6,
            (unsigned long)st.host_writes,
            st.bytes_written / 1e6,
            (unsigned long)st.host_flushes,
            (unsigned long)st.host_fua,
            (unsigned long)st.host_trims);
    fprintf(f,
            "nand   page reads %lu (buffer hits %lu, unmapped %lu)   programs %lu ops, %lu pages = "
            "%.1f MB"
            "   padding %.2f MB\n",
            (unsigned long)st.page_reads,
            (unsigned long)st.buffer_hits,
            (unsigned long)st.unmapped_reads,
            (unsigned long)st.prog_ops,
            (unsigned long)st.pages_programmed,
            nand_bytes / 1e6,
            st.pad_bytes / 1e6);
    if (st.bytes_written) {
        fprintf(f,
                "       WAF = NAND bytes / host bytes written = %.2f\n",
                (double)nand_bytes / st.bytes_written);
    }
    if (cfg.time_scale > 0) {
        for (int d = 0; d < cfg.dies; d++) {
            uint64_t *b = st.die_busy[d],
                     all = b[OP_READ] + b[OP_PROG] + b[OP_ERASE] + st.die_redo[d];
            fprintf(f,
                    "die%-2d  busy %8.1f ms %5.1f%%   read %5.1f%%  program %5.1f%%  erase %5.1f%% "
                    " (GC %5.1f%%)  suspend %lu\n",
                    d,
                    all / 1e6,
                    pct(all, el),
                    pct(b[OP_READ], el),
                    pct(b[OP_PROG], el),
                    pct(b[OP_ERASE], el),
                    pct(st.die_gc[d], el),
                    (unsigned long)st.die_susp[d]);
        }
        fprintf(f,
                "bus    busy %8.1f ms %5.1f%%   nand channel busy %5.1f%%\n",
                st.bus_busy / 1e6,
                pct(st.bus_busy, el),
                pct(st.chan_busy, el));
        if (st.slot_stall) {
            fprintf(f,
                    "SRAM   writes waited for a free slot: %.3f s in total (sum over requests)\n",
                    st.slot_stall / 1e9);
        }
        if (!cfg.cmdq) {
            uint64_t n, m;
            uint64_t p50 = lat_pct(st.lat[LAT_QREAD], 50, &n),
                     p99 = lat_pct(st.lat[LAT_QREAD], 99, &n);
            uint64_t wp99 = lat_pct(st.lat[LAT_QWRITE], 99, &m);
            fprintf(f,
                    "queue  cmdq=0, one command at a time. longest queue %lu, bad picks %lu\n",
                    (unsigned long)st.hq_maxq,
                    (unsigned long)st.hq_bad);
            if (n) {
                fprintf(f,
                        "queue  read  wait p50 %lu us  p99 %lu us  max %.1f ms  (%lu requests)\n",
                        (unsigned long)p50,
                        (unsigned long)p99,
                        st.hq_wait_max[0] / 1e6,
                        (unsigned long)n);
            }
            if (m) {
                fprintf(f,
                        "queue  write wait per part: p99 %lu us  max %.1f ms  (%lu requests in %lu "
                        "parts, %lu split)\n",
                        (unsigned long)wp99,
                        st.hq_wait_max[1] / 1e6,
                        (unsigned long)st.hq_reqs[1],
                        (unsigned long)st.hq_parts[1],
                        (unsigned long)st.hq_split[1]);
            }
        }
        static const char *ln[] = {"read ", "write", "flush"};
        for (int k = 0; k < 3; k++) {
            uint64_t n;
            uint64_t p50 = lat_pct(st.lat[k], 50, &n), p99 = lat_pct(st.lat[k], 99, &n),
                     p999 = lat_pct(st.lat[k], 99.9, &n);
            if (n) {
                fprintf(f,
                        "%s  latency inside the device: mean %.0f us  p50 %lu us  p99 %lu us  "
                        "p99.9 %lu us  (%lu requests)\n",
                        ln[k],
                        lat_mean(st.lat[k]),
                        (unsigned long)p50,
                        (unsigned long)p99,
                        (unsigned long)p999,
                        (unsigned long)n);
            }
        }
    }
    ftl_stat(f, 0);
}

void model_health(FILE *f)
{
    housekeeping(now_ns());
    fprintf(f,
            "bkops_status=%d\nfree_blocks=%d\ngc_low=%d\ngc_high=%d\ngc_fg=%lu\ngc_bg=%lu\n",
            ftl_bkops_level(),
            ftl_free_blocks(),
            cfg.gc_low,
            cfg.gc_high,
            (unsigned long)st.gc_fg,
            (unsigned long)st.gc_bg);
}

void model_trace(FILE *f, int clear)
{
    housekeeping(now_ns());
    static const char *name[] = {"read", "program", "erase"}, *src[] = {"host", "gc", "map"};
    fprintf(f, "kind,die,start_us,end_us,aux,src\n");
    for (uint64_t i = 0; i < trace_n; i++) {
        struct ev *e = &trace[i];
        const char *k = e->kind < OP_NKIND     ? name[e->kind]
                        : e->kind == EV_HREAD  ? "host_read"
                        : e->kind == EV_HWRITE ? "host_write"
                        : e->kind == EV_HFLUSH ? "host_flush"
                                               : "host_trim";
        fprintf(f,
                "%s,%d,%.1f,%.1f,%u,%s\n",
                k,
                e->die,
                (int64_t)(e->t0 - trace_t0) / 1e3,
                (int64_t)(e->t1 - trace_t0) / 1e3,
                e->aux,
                src[e->src]);
    }
    if (clear) {
        trace_n = 0;
        trace_t0 = now_ns();
    }
}
