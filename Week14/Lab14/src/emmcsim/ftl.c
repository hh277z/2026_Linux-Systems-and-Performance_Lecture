/*
 * ftl.c: page-mapping FTL with blocks, a free pool and garbage collection.
 *
 * What it keeps (lecture p.6):
 *   l2p[lpn]    which physical unit holds the newest data of an lpn (page map, p.9)
 *   p2l[psa]    which lpn a physical unit belongs to (the OOB area, p.21)
 *   valid[psa]  1 if the unit holds the newest copy of its lpn
 *   blk[b]      state (free, open, full), valid units, erase count, last change
 *
 * Writes never overwrite: a new version goes to the next free unit of a write
 * stream and the old unit becomes invalid (out-of-place update, p.5).
 * There are three write streams, each with its own open block:
 *   host  data written by the host
 *   gc    valid units copied by GC (they tend to be cold, p.27)
 *   map   translation pages, only when cmt_kb > 0 (DFTL, p.16)
 *
 * When the host stream needs a new block and only gc_low free blocks are left,
 * GC runs first (foreground GC, p.31). The policy lives in gc.c. When the
 * device has been idle for bg_idle, GC refills the pool up to gc_high blocks
 * (background GC). Both reserve real NAND time through model.c.
 */
#include <stdlib.h>
#include <string.h>
#include "emmc.h"

#define FREE_UNIT UINT64_MAX
#define MAPBIT    (1ull << 63) /* p2l of a translation page: MAPBIT | mvpn */

struct blk {
    uint8_t state, kind;
    uint32_t valid, erases, inflight; /* inflight: host pages whose program has not ended */
    uint64_t mtime;
    uint32_t fprev, fnext; /* free pool, FIFO */
};

static uint32_t *l2p;
static uint64_t *lseq; /* sequence number of the mapped version (or of the last TRIM) */
static uint64_t *p2l;
static uint8_t *valid;
static struct blk *blk;
static uint32_t nfree, fhead = UINT32_MAX, ftail = UINT32_MAX;
static struct {
    uint32_t b, next;
    int open;
} cur[NSTREAM];
static uint64_t clock_units; /* logical time: host units written so far */
static int map_gc_wanted;

static uint32_t blk_of(uint32_t psa)
{
    return psa / cfg.units_per_blk;
}

/* ---------- geometry: which die and plane hold a unit ---------- */
static uint32_t page_in_blk(uint32_t psa)
{
    return (psa % cfg.units_per_blk) / cfg.upp;
}

int ftl_die_of(uint32_t psa)
{
    uint32_t p = page_in_blk(psa);
    return cfg.multiplane ? (int)((p / cfg.planes) % cfg.dies) : (int)(p % cfg.dies);
}

int ftl_plane_of(uint32_t psa)
{
    uint32_t p = page_in_blk(psa);
    return cfg.multiplane ? (int)(p % cfg.planes) : (int)((p / cfg.dies) % cfg.planes);
}

/* ---------- free pool ---------- */
static void free_push(uint32_t b)
{
    blk[b].fnext = UINT32_MAX;
    blk[b].fprev = ftail;
    if (ftail != UINT32_MAX) {
        blk[ftail].fnext = b;
    } else {
        fhead = b;
    }
    ftail = b;
    nfree++;
}

static void free_remove(uint32_t b)
{
    if (blk[b].fprev != UINT32_MAX) {
        blk[blk[b].fprev].fnext = blk[b].fnext;
    } else {
        fhead = blk[b].fnext;
    }
    if (blk[b].fnext != UINT32_MAX) {
        blk[blk[b].fnext].fprev = blk[b].fprev;
    } else {
        ftail = blk[b].fprev;
    }
    nfree--;
}

int ftl_free_blocks(void)
{
    return (int)nfree;
}

int ftl_init(void)
{
    uint64_t nunit = (uint64_t)cfg.nblk * cfg.units_per_blk;
    l2p = malloc(cfg.lpns * sizeof *l2p);
    lseq = calloc(cfg.lpns, sizeof *lseq);
    p2l = malloc(nunit * sizeof *p2l);
    valid = calloc(nunit, 1);
    blk = calloc(cfg.nblk, sizeof *blk);
    if (!l2p || !lseq || !p2l || !valid || !blk) {
        return -1;
    }
    memset(l2p, 0xFF, cfg.lpns * sizeof *l2p);
    for (uint64_t i = 0; i < nunit; i++) {
        p2l[i] = FREE_UNIT;
    }
    for (uint32_t b = 0; b < cfg.nblk; b++) {
        free_push(b); /* all erased at the factory */
    }
    return dftl_init();
}

uint32_t ftl_lookup(uint64_t lpn)
{
    return l2p[lpn];
}

/* ---------- the view gc.c uses ---------- */
uint32_t ftl_nblk(void)
{
    return cfg.nblk;
}
int ftl_blk_state(uint32_t b)
{
    return blk[b].state;
}
int ftl_blk_kind(uint32_t b)
{
    return blk[b].kind;
}
uint32_t ftl_blk_valid(uint32_t b)
{
    return blk[b].valid;
}
uint32_t ftl_blk_units(void)
{
    return cfg.units_per_blk;
}
uint32_t ftl_blk_erases(uint32_t b)
{
    return blk[b].erases;
}
uint64_t ftl_blk_mtime(uint32_t b)
{
    return blk[b].mtime;
}
uint64_t ftl_now(void)
{
    return clock_units;
}
void ftl_tick(void)
{
    clock_units++;
}

int ftl_blk_can_clean(uint32_t b)
{
    return b < cfg.nblk && blk[b].state == B_FULL && blk[b].kind == K_DATA && blk[b].inflight == 0;
}

int ftl_unit_valid(uint32_t b, uint32_t i)
{
    return b < cfg.nblk && i < cfg.units_per_blk && valid[(uint64_t)b * cfg.units_per_blk + i];
}

/* ---------- valid bits ---------- */
static void invalidate(uint32_t psa)
{
    if (!valid[psa]) {
        return;
    }
    valid[psa] = 0;
    uint32_t b = blk_of(psa);
    blk[b].valid--;
    blk[b].mtime = clock_units;
    store_erase(psa);
}

static void make_valid(uint32_t psa, uint64_t owner)
{
    p2l[psa] = owner;
    valid[psa] = 1;
    blk[blk_of(psa)].valid++;
}

/* ---------- allocation ---------- */
static void gc_foreground(void);
static void map_reclaim_empty(void);

static uint32_t take_free(void)
{
    uint32_t b = fhead;
    if (cfg.wl && !cfg.gc_builtin) {
        int pick = wl_pick_free();
        if (pick >= 0) {
            if ((uint32_t)pick < cfg.nblk && blk[pick].state == B_FREE) {
                b = (uint32_t)pick;
            } else {
                st.bad_picks++;
            }
        }
    }
    if (b != UINT32_MAX) {
        free_remove(b);
    }
    return b;
}

static void open_block(int stream)
{
    if (stream == S_HOST) {
        gc_foreground();
    }
    if (stream == S_MAP) {
        map_reclaim_empty();
    }
    uint32_t b = take_free();
    if (b == UINT32_MAX) { /* should not happen while gc_low >= 2 */
        fprintf(stderr, "emmcsim: no free block for stream %d\n", stream);
        abort();
    }
    blk[b].state = B_OPEN;
    blk[b].kind = stream == S_MAP ? K_MAP : K_DATA;
    blk[b].mtime = clock_units;
    cur[stream].b = b;
    cur[stream].next = 0;
    cur[stream].open = 1;
}

uint32_t ftl_alloc_unit(int stream)
{
    if (!cur[stream].open) {
        open_block(stream);
    }
    uint32_t b = cur[stream].b;
    uint32_t psa = b * cfg.units_per_blk + cur[stream].next++;
    blk[b].mtime = clock_units;
    if (cur[stream].next == cfg.units_per_blk) {
        blk[b].state = B_FULL;
        cur[stream].open = 0;
    }
    return psa;
}

/* After a partly filled internal page was programmed, its other units can
 * never be written: move the stream to the next page. */
void ftl_pad_stream(int stream)
{
    if (!cur[stream].open) {
        return;
    }
    uint32_t b = cur[stream].b;
    cur[stream].next = (cur[stream].next + cfg.upp - 1) / cfg.upp * cfg.upp;
    if (cur[stream].next >= cfg.units_per_blk) {
        blk[b].state = B_FULL;
        cur[stream].open = 0;
    }
}

/* Host data: a whole NAND page at a time (the SRAM buffer fills pages). */
uint32_t ftl_alloc_page(int stream)
{
    uint32_t first = ftl_alloc_unit(stream);
    for (uint32_t i = 1; i < cfg.upp; i++) {
        ftl_alloc_unit(stream);
    }
    blk[blk_of(first)].inflight++;
    return first;
}

void ftl_page_done(uint32_t psa)
{
    uint32_t b = blk_of(psa);
    if (blk[b].inflight) {
        blk[b].inflight--;
    }
}

/* ---------- host writes and TRIM ---------- */
int ftl_commit(uint64_t lpn, uint32_t psa, uint64_t seq)
{
    if (seq <= lseq[lpn]) {
        return 0; /* an older version: the unit stays invalid */
    }
    uint32_t old = l2p[lpn];
    if (old < LOST) {
        invalidate(old);
    }
    l2p[lpn] = psa;
    lseq[lpn] = seq;
    make_valid(psa, lpn);
    dftl_lookup(lpn, 1);
    return 1;
}

void ftl_trim(uint64_t lpn, uint64_t seq)
{
    if (seq > lseq[lpn]) {
        lseq[lpn] = seq;
    }
    uint32_t old = l2p[lpn];
    if (old == UNMAPPED) {
        return;
    }
    if (old < LOST) {
        invalidate(old);
    }
    l2p[lpn] = UNMAPPED;
    st.units_trimmed++;
    dftl_lookup(lpn, 1);
}

/* Restore from an image: write the unit once into the gc stream, no device time. */
uint64_t ftl_preload(uint64_t lpn)
{
    if (nfree <= (uint32_t)cfg.gc_low && !cur[S_GC].open) {
        return UNMAPPED;
    }
    uint32_t psa = ftl_alloc_unit(S_GC);
    l2p[lpn] = psa;
    lseq[lpn] = 0;
    make_valid(psa, lpn);
    return psa;
}

/* ---------- what gc.c may do ---------- */
void ftl_copy_unit(uint32_t b, uint32_t i)
{
    if (b >= cfg.nblk || i >= cfg.units_per_blk) {
        st.bad_picks++;
        return;
    }
    uint32_t psa = b * cfg.units_per_blk + i;
    if (!valid[psa] || (p2l[psa] & MAPBIT) || blk[b].kind != K_DATA) {
        st.bad_picks++;
        return;
    }
    uint64_t lpn = p2l[psa];
    uint64_t t = nand_read_unit(psa, ftl_t);
    uint32_t dst = ftl_alloc_unit(S_GC);
    store_move(psa, dst);
    valid[psa] = 0; /* the victim is about to be erased: no mtime change */
    blk[b].valid--;
    p2l[psa] = FREE_UNIT;
    l2p[lpn] = dst;
    make_valid(dst, lpn);
    nand_write_unit(S_GC, dst, t);
    st.gc_copied++;
    st.units_gc++;
    dftl_gc_moved(lpn);
}

static void erase_block(uint32_t b)
{
    uint32_t base = b * cfg.units_per_blk;
    for (uint32_t i = 0; i < cfg.units_per_blk; i++) {
        uint32_t psa = base + i;
        if (valid[psa]) { /* data lost: the lpn now reads as erased */
            valid[psa] = 0;
            if (!(p2l[psa] & MAPBIT)) {
                l2p[p2l[psa]] = LOST;
                st.lost_units++;
            }
        }
        store_erase(psa);
        p2l[psa] = FREE_UNIT;
    }
    blk[b].valid = 0;
    blk[b].erases++;
    blk[b].state = B_FREE;
    blk[b].mtime = clock_units;
    st.blk_erases++;
    nand_erase_block(b);
    free_push(b);
}

void ftl_erase(uint32_t b)
{
    if (!ftl_blk_can_clean(b)) {
        st.bad_picks++;
        return;
    }
    erase_block(b);
    dftl_gc_done();
}

/* ---------- running GC ---------- */
static int builtin_pick(void);
static void builtin_clean(uint32_t b);

static void gc_round(int v, uint64_t *counter)
{
    uint32_t b = (uint32_t)v;
    ftl_in_gc = 1;
    st.gc_u_sum += (double)blk[b].valid / cfg.units_per_blk;
    (*counter)++;
    if (cfg.gc_builtin) {
        builtin_clean(b);
    } else {
        gc_clean(b);
    }
    if (blk[b].state != B_FREE) {
        st.bad_picks++; /* gc_clean did not erase the victim */
    }
    dftl_gc_done();
    nand_kick(S_GC);
    nand_kick(S_MAP);
    ftl_in_gc = 0;
}

static void static_wl(void)
{
    if (!cfg.wl || cfg.gc_builtin) {
        return;
    }
    int v = wl_static_victim();
    if (v < 0) {
        return;
    }
    if (!ftl_blk_can_clean((uint32_t)v)) {
        st.bad_picks++;
        return;
    }
    gc_round(v, &st.gc_wl);
}

static int pick_checked(void)
{
    if (cfg.gc_builtin) {
        return builtin_pick();
    }
    int v = gc_pick_victim();
    if (v < 0 || !ftl_blk_can_clean((uint32_t)v)) {
        st.bad_picks++;
        return -1;
    }
    return v;
}

/* Built-in greedy GC: the block with the fewest valid units, copied and
 * erased here. Used with gc_builtin=1, and as an emergency when the policy in
 * gc.c freed nothing (a full block, or gc_clean did not erase). */
static int builtin_pick(void)
{
    uint32_t best = UINT32_MAX;
    for (uint32_t b = 0; b < cfg.nblk; b++) {
        if (ftl_blk_can_clean(b) && (best == UINT32_MAX || blk[b].valid < blk[best].valid)) {
            best = b;
        }
    }
    if (best == UINT32_MAX || blk[best].valid == cfg.units_per_blk) {
        return -1;
    }
    return (int)best;
}

static void builtin_clean(uint32_t b)
{
    for (uint32_t i = 0; i < cfg.units_per_blk; i++) {
        if (valid[b * cfg.units_per_blk + i]) {
            ftl_copy_unit(b, i);
        }
    }
    erase_block(b);
}

static int emergency_clean(void)
{
    int b = builtin_pick();
    if (b < 0) {
        return -1;
    }
    st.bad_picks++;
    ftl_in_gc = 1;
    st.gc_u_sum += (double)blk[b].valid / cfg.units_per_blk;
    st.gc_fg++;
    builtin_clean((uint32_t)b);
    dftl_gc_done();
    nand_kick(S_GC);
    nand_kick(S_MAP);
    ftl_in_gc = 0;
    return 0;
}

static void gc_foreground(void)
{
    int rounds = 0, ran = 0;
    while (nfree <= (uint32_t)cfg.gc_low && rounds++ < (int)cfg.nblk) {
        int v = pick_checked(), useless = 1;
        if (v >= 0) {
            uint32_t had = blk[v].valid;
            gc_round(v, &st.gc_fg);
            ran = 1;
            useless = blk[v].state != B_FREE || had == cfg.units_per_blk; /* nothing was freed */
        }
        if (useless && emergency_clean() < 0) {
            break;
        }
    }
    if (ran) {
        st.gc_stall++;
        static_wl();
    }
}

/* Background GC: model.c sets ftl_t to the moment the idle period allows GC
 * to start. Clean one victim at a time until the pool is full again or the
 * next host request arrives (until). */
void ftl_idle_gc(uint64_t until)
{
    int rounds = 0;
    while (nfree < (uint32_t)cfg.gc_high && ftl_t < until && rounds++ < (int)cfg.nblk) {
        int v = pick_checked();
        if (v < 0 || blk[v].valid == cfg.units_per_blk) {
            break;
        }
        uint64_t t0 = ftl_t;
        gc_round(v, &st.gc_bg);
        if (blk[v].state != B_FREE) {
            break; /* gc_clean did not erase: stop for now */
        }
        static_wl();
        if (ftl_work_end > ftl_t) {
            ftl_t = ftl_work_end; /* the next victim starts after this one */
        }
        if (ftl_t <= t0) {
            break;
        }
        nand_prune(ftl_t < until ? ftl_t : until);
    }
}

int ftl_bkops_level(void)
{
    /* like EXT_CSD BKOPS_STATUS (lecture p.69): 0 none ... 3 urgent */
    int lo = cfg.gc_low, hi = cfg.gc_high, f = (int)nfree;
    if (f <= lo) {
        return 3;
    }
    if (f < lo + (hi - lo) / 3) {
        return 2;
    }
    if (f < hi) {
        return 1;
    }
    return 0;
}

/* ---------- translation pages (used by dftl.c) ---------- */
uint32_t ftl_map_write(uint32_t mvpn, uint32_t old)
{
    if (old != UNMAPPED) {
        invalidate(old);
    }
    uint32_t psa = ftl_alloc_unit(S_MAP);
    make_valid(psa, MAPBIT | mvpn);
    st.units_map++;
    map_gc_wanted = 1;
    return psa;
}

/* A full map block with no valid unit is erased right away. */
static void map_reclaim_empty(void)
{
    for (uint32_t b = 0; b < cfg.nblk; b++) {
        if (blk[b].state == B_FULL && blk[b].kind == K_MAP && blk[b].valid == 0) {
            erase_block(b);
        }
    }
}

/* Keep the map blocks few: when there are more than two full ones, move the
 * valid translation pages of the emptiest one and erase it (lecture p.25). */
void ftl_map_gc(void)
{
    if (!map_gc_wanted) {
        return;
    }
    map_gc_wanted = 0;
    uint32_t nmap = 0, victim = UINT32_MAX;
    for (uint32_t b = 0; b < cfg.nblk; b++) {
        if (blk[b].state != B_FULL || blk[b].kind != K_MAP) {
            continue;
        }
        nmap++;
        if (victim == UINT32_MAX || blk[b].valid < blk[victim].valid) {
            victim = b;
        }
    }
    if (nmap <= 2 || victim == UINT32_MAX) {
        return;
    }
    uint32_t base = victim * cfg.units_per_blk;
    for (uint32_t i = 0; i < cfg.units_per_blk; i++) {
        uint32_t psa = base + i;
        if (!valid[psa]) {
            continue;
        }
        uint32_t mvpn = (uint32_t)(p2l[psa] & ~MAPBIT);
        uint64_t t = nand_read_unit(psa, ftl_t);
        uint32_t dst = ftl_alloc_unit(S_MAP);
        valid[psa] = 0;
        blk[victim].valid--;
        make_valid(dst, MAPBIT | mvpn);
        nand_write_unit(S_MAP, dst, t);
        st.units_map++;
        dftl_map_moved(mvpn, dst);
    }
    erase_block(victim);
}

/* ---------- reporting ---------- */
static void blk_summary(uint32_t *nfull, uint32_t *nmap, uint64_t *vunits, uint32_t *emin,
                        uint32_t *emax, double *eavg)
{
    *nfull = *nmap = 0;
    *vunits = 0;
    *emin = UINT32_MAX;
    *emax = 0;
    uint64_t esum = 0;
    for (uint32_t b = 0; b < cfg.nblk; b++) {
        if (blk[b].kind == K_MAP && blk[b].state != B_FREE) {
            (*nmap)++;
        } else if (blk[b].state == B_FULL) {
            (*nfull)++;
        }
        *vunits += blk[b].valid;
        if (blk[b].erases < *emin) {
            *emin = blk[b].erases;
        }
        if (blk[b].erases > *emax) {
            *emax = blk[b].erases;
        }
        esum += blk[b].erases;
    }
    *eavg = (double)esum / cfg.nblk;
}

void ftl_stat(FILE *f, int raw)
{
    uint32_t nfull, nmap, emin, emax;
    uint64_t vunits;
    double eavg;
    blk_summary(&nfull, &nmap, &vunits, &emin, &emax, &eavg);
    uint64_t victims = st.gc_fg + st.gc_bg + st.gc_wl;
    double u = victims ? st.gc_u_sum / victims : 0;
    double waf_gc = st.units_host ? (double)(st.units_host + st.units_gc) / st.units_host : 0;
    if (raw) {
        fprintf(
            f,
            "blocks=%u\nexported_blocks=%lu\nfree_blocks=%u\nfull_data_blocks=%u\nmap_blocks=%u\n",
            cfg.nblk,
            (unsigned long)(cfg.lpns / cfg.units_per_blk),
            nfree,
            nfull,
            nmap);
        fprintf(f,
                "valid_units=%lu\nunits_per_block=%u\nunits_host=%lu\nunits_gc=%lu\nunits_map=%"
                "lu\nunits_trimmed=%lu\n",
                (unsigned long)vunits,
                cfg.units_per_blk,
                (unsigned long)st.units_host,
                (unsigned long)st.units_gc,
                (unsigned long)st.units_map,
                (unsigned long)st.units_trimmed);
        fprintf(f,
                "blk_erases=%lu\nerase_min=%u\nerase_max=%u\nerase_avg=%.2f\n",
                (unsigned long)st.blk_erases,
                emin,
                emax,
                eavg);
        fprintf(f,
                "gc_fg=%lu\ngc_bg=%lu\ngc_wl=%lu\ngc_copied=%lu\ngc_victim_u=%.4f\ngc_stall=%lu\n",
                (unsigned long)st.gc_fg,
                (unsigned long)st.gc_bg,
                (unsigned long)st.gc_wl,
                (unsigned long)st.gc_copied,
                u,
                (unsigned long)st.gc_stall);
        fprintf(f, "waf_gc=%.4f\n", waf_gc);
        fprintf(
            f,
            "cmt_lookups=%lu\ncmt_hits=%lu\ncmt_dirty_evict=%lu\nmap_reads=%lu\nmap_writes=%lu\n",
            (unsigned long)st.cmt_lookups,
            (unsigned long)st.cmt_hits,
            (unsigned long)st.cmt_dirty_evict,
            (unsigned long)st.map_reads,
            (unsigned long)st.map_writes);
        fprintf(f,
                "cmt_kb=%u\nbkops_status=%d\nlost_units=%lu\nbad_picks=%lu\n",
                cfg.cmt_kb,
                ftl_bkops_level(),
                (unsigned long)st.lost_units,
                (unsigned long)st.bad_picks);
        return;
    }
    fprintf(f,
            "ftl    blocks %u (exported %lu, OP %.0f%%)  free %u  full data %u  map %u   valid "
            "%.1f%% of physical\n",
            cfg.nblk,
            (unsigned long)(cfg.lpns / cfg.units_per_blk),
            cfg.op_pct,
            nfree,
            nfull,
            nmap,
            100.0 * vunits / ((double)cfg.nblk * cfg.units_per_blk));
    fprintf(f,
            "       units programmed: host %lu  gc copies %lu  map %lu   trimmed %lu\n",
            (unsigned long)st.units_host,
            (unsigned long)st.units_gc,
            (unsigned long)st.units_map,
            (unsigned long)st.units_trimmed);
    fprintf(f,
            "gc     victims: foreground %lu  background %lu  wear leveling %lu   avg victim valid "
            "u = %.3f"
            "   (host + gc) / host = %.2f\n",
            (unsigned long)st.gc_fg,
            (unsigned long)st.gc_bg,
            (unsigned long)st.gc_wl,
            u,
            waf_gc);
    fprintf(f,
            "wear   block erases %lu   erase count per block min %u  avg %.1f  max %u\n",
            (unsigned long)st.blk_erases,
            emin,
            eavg,
            emax);
    if (dftl_enabled()) {
        fprintf(f,
                "dftl   CMT %u KB: lookups %lu  hit %.1f%%  dirty evictions %lu   translation "
                "reads %lu  writes %lu\n",
                cfg.cmt_kb,
                (unsigned long)st.cmt_lookups,
                st.cmt_lookups ? 100.0 * st.cmt_hits / st.cmt_lookups : 0.0,
                (unsigned long)st.cmt_dirty_evict,
                (unsigned long)st.map_reads,
                (unsigned long)st.map_writes);
    }
    if (st.lost_units || st.bad_picks) {
        fprintf(f,
                "BUG    lost units %lu   bad picks %lu (see gc.c)\n",
                (unsigned long)st.lost_units,
                (unsigned long)st.bad_picks);
    }
}

void ftl_dump_blocks(FILE *f)
{
    static const char *sn[] = {"free", "open", "full"}, *kn[] = {"data", "map"};
    fprintf(f, "block,state,kind,valid,erases,mtime\n");
    for (uint32_t b = 0; b < cfg.nblk; b++) {
        fprintf(f,
                "%u,%s,%s,%u,%u,%lu\n",
                b,
                sn[blk[b].state],
                kn[blk[b].kind],
                blk[b].valid,
                blk[b].erases,
                (unsigned long)blk[b].mtime);
    }
}
