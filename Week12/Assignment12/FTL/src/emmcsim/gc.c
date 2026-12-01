/*
 * gc.c: garbage collection and wear leveling policy (lecture p.23, p.27, p.30).
 * Assignment 12, Level 1: fill in the four functions marked TODO.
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
 * Settings: cfg.gc_policy (GC_GREEDY or GC_CB), cfg.wl_gap.
 *
 * emmcsim checks what you do: a wrong block or an erase that loses valid data
 * is counted in "emmcctl stat" (BUG line, bad_picks and lost_units), and an
 * lpn whose data was erased reads back as 0xFF.
 */
#include "emmc.h"

/* Return the block GC should clean next, or -1 if there is none.
 * Only blocks with ftl_blk_can_clean(b) == 1 may be returned.
 *   GC_GREEDY  the block with the fewest valid units
 *   GC_CB      the block with the largest age * (1 - u) / (2u), u = valid / units,
 *              age = ftl_now() - ftl_blk_mtime(b) (lecture p.27)            */
int gc_pick_victim(void)
{
    /* TODO */
    return -1;
}

/* Clean block b: move every valid unit to the GC stream, then erase b.
 * The order matters: what is erased before it was copied is gone (p.23, p.26). */
void gc_clean(uint32_t b)
{
    /* TODO */
    (void)b;
}

/* Dynamic wear leveling (only called when wl=1): which free block should the
 * FTL open next? Return a block with ftl_blk_state(b) == B_FREE, or -1 to take
 * the oldest free block (p.30).                                             */
int wl_pick_free(void)
{
    /* TODO */
    return -1;
}

/* Static wear leveling (only called when wl=1, after GC): if the erase counts
 * of the blocks differ by more than cfg.wl_gap, return a cleanable block whose
 * data has not moved for a long time, so that GC moves it and the worn-little
 * block joins the free pool. Otherwise return -1 (p.30).                    */
int wl_static_victim(void)
{
    /* TODO */
    return -1;
}
