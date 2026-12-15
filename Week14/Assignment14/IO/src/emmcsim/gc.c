/*
 * gc.c: garbage collection and wear leveling policy (lecture p.23, p.27, p.30).
 *
 * ftl.c calls these functions; they only decide and use the ftl_* calls below.
 *
 *   gc_pick_victim()    which full block to clean (greedy or cost-benefit, p.27)
 *   gc_clean(b)         copy the valid units of b, then erase b (p.23)
 *   wl_pick_free()      which free block to open next (dynamic WL, p.30)
 *   wl_static_victim()  a cold block whose data should move (static WL, p.30)
 *
 * Read-only view of the FTL:
 *   ftl_nblk(), ftl_blk_units()            number of blocks, 4 KB units per block
 *   ftl_blk_state(b)                       B_FREE, B_OPEN, B_FULL
 *   ftl_blk_can_clean(b)                   1 if b may be a victim (full data block)
 *   ftl_blk_valid(b), ftl_unit_valid(b,i)  valid units of b, is unit i valid
 *   ftl_blk_erases(b)                      erase count of b
 *   ftl_blk_mtime(b), ftl_now()            logical time (host units written) of the
 *                                          last write or invalidation in b, and now
 * Actions:
 *   ftl_copy_unit(b, i)                    move valid unit i of b to the GC stream
 *   ftl_erase(b)                           erase b; it joins the free pool
 */
#include "emmc.h"

int gc_pick_victim(void)
{
    uint32_t n = ftl_nblk(), units = ftl_blk_units();
    uint64_t now = ftl_now();
    int best = -1;
    double best_score = 0;
    for (uint32_t b = 0; b < n; b++) {
        if (!ftl_blk_can_clean(b)) {
            continue;
        }
        uint32_t v = ftl_blk_valid(b);
        double score;
        if (cfg.gc_policy == GC_GREEDY) {
            score = (double)(units - v); /* fewest valid units */
        } else {
            if (v == 0) {
                return (int)b; /* nothing to copy: always best */
            }
            double u = (double)v / units;
            double age = (double)(now - ftl_blk_mtime(b)) + 1;
            score = age * (1 - u) / (2 * u); /* benefit / cost (p.27) */
        }
        if (best < 0 || score > best_score) {
            best = (int)b;
            best_score = score;
        }
    }
    return best;
}

void gc_clean(uint32_t b)
{
    uint32_t units = ftl_blk_units();
    for (uint32_t i = 0; i < units; i++) {
        if (ftl_unit_valid(b, i)) {
            ftl_copy_unit(b, i);
        }
    }
    ftl_erase(b);
}

int wl_pick_free(void)
{
    uint32_t n = ftl_nblk();
    int best = -1;
    for (uint32_t b = 0; b < n; b++) {
        if (ftl_blk_state(b) == B_FREE &&
            (best < 0 || ftl_blk_erases(b) < ftl_blk_erases((uint32_t)best))) {
            best = (int)b;
        }
    }
    return best;
}

int wl_static_victim(void)
{
    uint32_t n = ftl_nblk(), lo = UINT32_MAX, hi = 0;
    int cold = -1;
    for (uint32_t b = 0; b < n; b++) {
        uint32_t e = ftl_blk_erases(b);
        if (e > hi) {
            hi = e;
        }
        if (e < lo) {
            lo = e;
        }
    }
    if (hi - lo <= cfg.wl_gap) {
        return -1;
    }
    for (uint32_t b = 0; b < n; b++) {
        if (ftl_blk_can_clean(b) &&
            (cold < 0 || ftl_blk_erases(b) < ftl_blk_erases((uint32_t)cold))) {
            cold = (int)b;
        }
    }
    if (cold >= 0 && ftl_blk_erases((uint32_t)cold) >= hi) {
        return -1;
    }
    return cold;
}
