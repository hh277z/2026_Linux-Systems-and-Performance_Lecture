/*
 * dftl.c: demand-based page mapping (DFTL, Gupta, Kim, Urgaonkar, ASPLOS 2009;
 * lecture p.15-19, p.24-25).
 *
 * With cmt_kb = 0 the whole page map is in SRAM and this file does nothing.
 * With cmt_kb > 0:
 *   translation page  4 KB unit on NAND with the map entries of 512 lpns
 *                     (8 B entries as in the DFTL slides, p.16-17): mvpn = lpn / 512
 *   GTD               in SRAM: where each translation page is (p.16)
 *   CMT               in SRAM: cmt_kb * 1024 / 8 recently used entries, segmented
 *                     LRU (probationary, protected), as in the paper (p.19)
 *
 * ftl.c keeps the true map in l2p[] so that data stays correct. This file adds
 * the NAND work a real DFTL would need:
 *   CMT miss      read the translation page before the data read (p.17)
 *   dirty victim  read the old translation page, write a new one with every
 *                 dirty entry of that page (batch update, p.17-18)
 *   GC            entries of moved units change: cached ones become dirty,
 *                 others are written back per translation page after the victim (p.24)
 *   FLUSH         every dirty entry is written back
 * A translation page write goes to the map stream like any other unit and is
 * programmed when its NAND page is full (or at FLUSH).
 */
#include <stdlib.h>
#include <string.h>
#include "emmc.h"

#define EPP  512u /* entries per translation page */
#define NONE UINT32_MAX

struct ent {
    uint64_t lpn;
    uint32_t prev, next;   /* LRU list of its segment */
    uint32_t hnext;        /* hash chain */
    uint32_t dprev, dnext; /* dirty list of its translation page */
    uint8_t used, dirty, prot;
};

static uint32_t cap, prot_cap, nused, nprot;
static uint32_t ntp;
static uint32_t *gtd; /* mvpn -> psa of the translation page */
static struct ent *E;
static uint32_t *hash, hmask;
static uint32_t lru_head[2], lru_tail[2]; /* [0] probationary, [1] protected; head = most recent */
static uint32_t *dhead;                   /* per mvpn: first dirty entry */
static uint8_t *gc_pend;                  /* per mvpn: GC changed an uncached entry */
static uint32_t *gc_list, ngc;
static uint32_t free_top, *free_stack;

int dftl_enabled(void)
{
    return cap > 0;
}

int dftl_init(void)
{
    cap = (uint32_t)((uint64_t)cfg.cmt_kb * 1024 / 8);
    if (!cap) {
        return 0;
    }
    prot_cap = cap / 2;
    ntp = (uint32_t)((cfg.lpns + EPP - 1) / EPP);
    uint32_t hs = 1;
    while (hs < 2 * cap) {
        hs <<= 1;
    }
    hmask = hs - 1;
    gtd = malloc(ntp * sizeof *gtd);
    E = calloc(cap, sizeof *E);
    hash = malloc(hs * sizeof *hash);
    dhead = malloc(ntp * sizeof *dhead);
    gc_pend = calloc(ntp, 1);
    gc_list = malloc(ntp * sizeof *gc_list);
    free_stack = malloc(cap * sizeof *free_stack);
    if (!gtd || !E || !hash || !dhead || !gc_pend || !gc_list || !free_stack) {
        return -1;
    }
    memset(gtd, 0xFF, ntp * sizeof *gtd); /* no translation page yet: all unmapped */
    memset(hash, 0xFF, hs * sizeof *hash);
    memset(dhead, 0xFF, ntp * sizeof *dhead);
    for (uint32_t i = 0; i < cap; i++) {
        free_stack[i] = cap - 1 - i;
    }
    free_top = cap;
    lru_head[0] = lru_head[1] = lru_tail[0] = lru_tail[1] = NONE;
    return 0;
}

/* ---------- small list helpers ---------- */
static uint32_t hslot(uint64_t lpn)
{
    return (uint32_t)((lpn * 0x9E3779B97F4A7C15ull) >> 32) & hmask;
}

static uint32_t find(uint64_t lpn)
{
    for (uint32_t i = hash[hslot(lpn)]; i != NONE; i = E[i].hnext) {
        if (E[i].lpn == lpn) {
            return i;
        }
    }
    return NONE;
}

static void lru_unlink(uint32_t i)
{
    int s = E[i].prot;
    if (E[i].prev != NONE) {
        E[E[i].prev].next = E[i].next;
    } else {
        lru_head[s] = E[i].next;
    }
    if (E[i].next != NONE) {
        E[E[i].next].prev = E[i].prev;
    } else {
        lru_tail[s] = E[i].prev;
    }
    if (s) {
        nprot--;
    }
}

static void lru_push(uint32_t i, int s)
{
    E[i].prot = (uint8_t)s;
    E[i].prev = NONE;
    E[i].next = lru_head[s];
    if (lru_head[s] != NONE) {
        E[lru_head[s]].prev = i;
    } else {
        lru_tail[s] = i;
    }
    lru_head[s] = i;
    if (s) {
        nprot++;
    }
}

static void dirty_on(uint32_t i)
{
    if (E[i].dirty) {
        return;
    }
    uint32_t m = (uint32_t)(E[i].lpn / EPP);
    E[i].dirty = 1;
    E[i].dprev = NONE;
    E[i].dnext = dhead[m];
    if (dhead[m] != NONE) {
        E[dhead[m]].dprev = i;
    }
    dhead[m] = i;
}

static void dirty_off(uint32_t i)
{
    if (!E[i].dirty) {
        return;
    }
    uint32_t m = (uint32_t)(E[i].lpn / EPP);
    if (E[i].dprev != NONE) {
        E[E[i].dprev].dnext = E[i].dnext;
    } else {
        dhead[m] = E[i].dnext;
    }
    if (E[i].dnext != NONE) {
        E[E[i].dnext].dprev = E[i].dprev;
    }
    E[i].dirty = 0;
}

/* ---------- translation page write-back ---------- */
/* Read the old translation page (to merge), write the new one, and clean
 * every dirty entry of that page. Returns the end of the read. */
static uint64_t writeback(uint32_t m)
{
    uint64_t t = ftl_t;
    if (gtd[m] != UNMAPPED) {
        t = nand_read_unit(gtd[m], ftl_t);
        st.map_reads++;
    }
    uint32_t psa = ftl_map_write(m, gtd[m]);
    gtd[m] = psa;
    nand_write_unit(S_MAP, psa, t);
    st.map_writes++;
    while (dhead[m] != NONE) {
        dirty_off(dhead[m]);
    }
    gc_pend[m] = 0;
    return t;
}

void dftl_map_moved(uint32_t mvpn, uint32_t psa)
{
    if (cap) {
        gtd[mvpn] = psa;
    }
}

/* Make room for one entry: the probationary LRU entry leaves first. */
static uint64_t evict(void)
{
    uint32_t v = lru_tail[0] != NONE ? lru_tail[0] : lru_tail[1];
    uint64_t t = ftl_t;
    if (E[v].dirty) {
        st.cmt_dirty_evict++;
        t = writeback((uint32_t)(E[v].lpn / EPP));
    }
    lru_unlink(v);
    uint32_t *pp = &hash[hslot(E[v].lpn)];
    while (*pp != v) {
        pp = &E[*pp].hnext;
    }
    *pp = E[v].hnext;
    E[v].used = 0;
    nused--;
    free_stack[free_top++] = v;
    return t;
}

/* Hit: probationary -> protected; a full protected segment pushes its LRU
 * entry back to probationary. */
static void touch(uint32_t i)
{
    lru_unlink(i);
    if (!E[i].prot && nprot >= prot_cap && lru_tail[1] != NONE) {
        uint32_t d = lru_tail[1];
        lru_unlink(d);
        lru_push(d, 0);
    }
    lru_push(i, 1);
}

uint64_t dftl_lookup(uint64_t lpn, int dirty)
{
    if (!cap) {
        return ftl_t;
    }
    st.cmt_lookups++;
    uint32_t i = find(lpn);
    if (i != NONE) {
        st.cmt_hits++;
        touch(i);
        if (dirty) {
            dirty_on(i);
        }
        return ftl_t;
    }
    uint32_t m = (uint32_t)(lpn / EPP);
    uint64_t ready = ftl_t;
    if (gtd[m] != UNMAPPED) {
        ready = nand_read_unit(gtd[m], ftl_t);
        st.map_reads++;
    }
    if (nused == cap) {
        uint64_t e = evict();
        if (e > ready) {
            ready = e;
        }
    }
    i = free_stack[--free_top];
    E[i].lpn = lpn;
    E[i].used = 1;
    E[i].dirty = 0;
    E[i].hnext = hash[hslot(lpn)];
    hash[hslot(lpn)] = i;
    nused++;
    lru_push(i, 0);
    if (dirty) {
        dirty_on(i);
    }
    ftl_map_gc();
    return ready;
}

void dftl_gc_moved(uint64_t lpn)
{
    if (!cap) {
        return;
    }
    uint32_t i = find(lpn);
    if (i != NONE) {
        dirty_on(i);
        return;
    }
    uint32_t m = (uint32_t)(lpn / EPP);
    if (!gc_pend[m]) {
        gc_pend[m] = 1;
        gc_list[ngc++] = m;
    }
}

void dftl_gc_done(void)
{
    if (!cap) {
        return;
    }
    for (uint32_t k = 0; k < ngc; k++) {
        if (gc_pend[gc_list[k]]) {
            writeback(gc_list[k]);
        }
    }
    ngc = 0;
    ftl_map_gc();
}

uint64_t dftl_flush(void)
{
    if (!cap) {
        return ftl_t;
    }
    for (uint32_t m = 0; m < ntp; m++) {
        if (dhead[m] != NONE) {
            writeback(m);
        }
    }
    nand_seal(S_MAP);
    ftl_map_gc();
    return ftl_work_end;
}
