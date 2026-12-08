/*
 * emmcsim: nbdkit plugin that models a TV eMMC, now with an FTL that does
 * garbage collection (Week 12).
 *
 * I/O reaches this plugin through the real Linux block layer and the nbd
 * driver. The plugin keeps the data in RAM, decides where each 4 KB unit
 * lives on NAND, and decides when each request completes.
 *
 *   emmcsim.c  nbdkit callbacks, configuration, control socket
 *   model.c    timing: host bus, NAND channel, dies, SRAM buffer, flush, idle GC
 *   store.c    data of every physical 4 KB unit, volatile versions, image file
 *   ftl.c      page mapping, blocks, free pool, write streams, TRIM, wear counters
 *   gc.c       victim selection, cleaning, wear leveling (Assignment 12, Level 1)
 *   dftl.c     cached mapping table (CMT) and translation pages (lecture p.15-19)
 *
 * Words used in the code (lecture p.6, p.9, p.23):
 *   unit   4 KB, the mapping unit. A NAND page (16 KB) holds 4 units.
 *   lpn    logical unit number = byte offset / 4 KB
 *   psa    physical unit address = (block * pages per block + page) * units per page + slot
 *   block  the erase and GC unit: the same block number in every die and plane,
 *          erased together (64 pages x 16 KB x 2 dies x 2 planes = 4 MB, p.6)
 */
#ifndef EMMC_H
#define EMMC_H

#include <stdint.h>
#include <stddef.h>
#include <pthread.h>
#include <stdio.h>

#define BLK        4096u          /* mapping unit */
#define MAX_DIES   16
#define MAX_PLANES 4
#define UNMAPPED   0xFFFFFFFFu
#define LOST       0xFFFFFFFEu    /* the unit was erased while still valid (an FTL bug) */

enum stream { S_HOST, S_GC, S_MAP, NSTREAM };        /* where a new unit is written */
enum op_kind { OP_READ, OP_PROG, OP_ERASE, OP_NKIND };
enum lat_kind { LAT_READ, LAT_WRITE, LAT_FLUSH };
#define LAT_N 65536                /* 1 us buckets up to 8 ms, then 64 us buckets up to about 3.7 s */
enum suspend_mode { SUSP_OFF, SUSP_IPS, SUSP_IPC };
enum gc_policy { GC_GREEDY, GC_CB };
enum blk_state { B_FREE, B_OPEN, B_FULL };
enum blk_kind { K_DATA, K_MAP };   /* host and GC data, or translation pages */

/* Every time below is in nanoseconds and already multiplied by time_scale. */
struct cfg {
    uint64_t size;                 /* exported size in bytes */
    int dies, planes, multiplane;
    uint32_t page;                 /* NAND page size in bytes */
    uint32_t pages_per_block;      /* per plane */
    uint64_t t_r, t_prog, t_bers;
    uint32_t host_mbps, nand_mbps; /* host bus and NAND channel bandwidth */
    uint64_t t_cmd;                /* command transfer on the host bus */
    uint32_t buffer_slots;         /* SRAM write buffer, in pages */
    int cache;                     /* 1: volatile write cache, FLUSH/FUA needed */
    int read_priority;             /* 1: reads go ahead of queued programs */
    int suspend;                   /* enum suspend_mode */
    uint64_t suspend_phase;        /* one ISPP phase of a program or erase */
    uint32_t suspend_max;          /* suspensions allowed per operation, 0 = no limit */
    double time_scale;             /* 0 = count only: no device time at all */
    /* FTL (Week 12) */
    double op_pct;                 /* over-provisioning: spare / exported, in % (p.29) */
    int gc_low;                    /* foreground GC when free blocks <= gc_low (p.31) */
    int gc_high;                   /* idle GC refills the free pool up to gc_high blocks */
    uint64_t bg_idle;              /* idle time before background GC starts, 0 = never */
    int gc_policy;                 /* enum gc_policy (p.27) */
    int wl;                        /* 1: wear leveling in gc.c (p.30) */
    uint32_t wl_gap;               /* static WL when max - min erase count > wl_gap */
    int gc_builtin;                /* 1: built-in greedy GC, gc.c is not called (Assignment 12, Levels 2 and 3) */
    uint32_t cmt_kb;               /* 0 = whole map in SRAM, else DFTL with this CMT (p.14-19) */
    /* geometry, derived */
    uint32_t upp;                  /* units per NAND page */
    uint32_t pages_per_blk;        /* pages in one block over all dies and planes */
    uint32_t units_per_blk;
    uint32_t nblk;                 /* physical blocks */
    uint64_t lpns;                 /* exported units */
    char conf[256], image[256], save[256], ctl[100];   /* ctl fits sun_path */
};

/* Counters shown by "emmcctl stat". Times are in ns. */
struct stats {
    uint64_t t_reset;
    uint64_t host_reads, host_writes, host_flushes, host_fua, host_trims;
    uint64_t bytes_read, bytes_written, units_trimmed;
    uint64_t page_reads, buffer_hits, unmapped_reads;
    uint64_t prog_ops, pages_programmed, pad_bytes;
    uint64_t units_host, units_gc, units_map;          /* units programmed, by stream */
    uint64_t blk_erases;                               /* blocks erased (each = one erase per die) */
    uint64_t gc_fg, gc_bg, gc_wl, gc_copied;           /* victims cleaned, units copied */
    double   gc_u_sum;                                 /* sum of victim valid fractions */
    uint64_t gc_stall;                                 /* foreground GC rounds that delayed a host write */
    uint64_t map_reads, map_writes, cmt_lookups, cmt_hits, cmt_dirty_evict;
    uint64_t lost_units, bad_picks;                    /* FTL bugs (Assignment 12) */
    uint64_t die_busy[MAX_DIES][OP_NKIND], die_gc[MAX_DIES], die_redo[MAX_DIES], die_susp[MAX_DIES];
    uint64_t bus_busy, chan_busy, slot_stall;
    uint32_t lat[3][LAT_N];        /* device-side latency histogram */
};

extern struct cfg cfg;
extern struct stats st;
extern pthread_mutex_t dev_lock;   /* one lock protects model, store and ftl */
extern int dev_dead;               /* set by powercut: every request fails */

uint64_t now_ns(void);
void sleep_until(uint64_t t);

/* ---------- model.c ---------- */
struct waitref { int die; uint64_t op; };
#define MAX_WAIT 64
int  model_init(void);
uint64_t model_read(uint64_t off, uint32_t len, void *buf);           /* returns completion time */
uint64_t model_write(uint64_t off, uint32_t len, const void *buf, int fua,
                     struct waitref *w, int *nw);
uint64_t model_flush(struct waitref *w, int *nw);
uint64_t model_trim(uint64_t off, uint32_t len);
uint64_t model_wait_end(const struct waitref *w, int nw);              /* 0 when all are done */
void model_powercut(void);
void model_idle(void);             /* run background GC for the idle time so far */
void model_stat(FILE *f, int raw);
void model_health(FILE *f);
void model_trace(FILE *f, int clear);
void model_reset_stats(void);
void model_lat(int kind, uint64_t ns);
/* used by ftl.c, gc.c and dftl.c: NAND work for FTL-internal I/O, reserved at ftl_t */
extern uint64_t ftl_t;             /* "now" for internal work */
extern uint64_t ftl_work_end;      /* latest end of the internal work queued so far */
extern int ftl_in_gc;              /* 1 while GC runs: die time is counted as GC time */
uint64_t nand_read_unit(uint32_t psa, uint64_t ready);   /* page read + channel, returns end */
void nand_write_unit(int stream, uint32_t psa, uint64_t ready);
void nand_seal(int stream);        /* program a partly filled internal page now (padding) */
void nand_kick(int stream);        /* program pages that wait for a partner plane */
void nand_erase_block(uint32_t b);
void nand_prune(uint64_t t);       /* forget operations that ended before t */

/* ---------- store.c ---------- */
struct ver {
    uint64_t lba, seq;
    struct ver *next;              /* next version in the same NAND page */
    uint8_t *data;                 /* BLK bytes; moves to the unit when the program ends */
};
int  store_init(void);
const uint8_t *store_latest(uint64_t lba, int *pending);
struct ver *store_new_version(uint64_t lba, const void *buf, uint32_t boff, uint32_t len, uint64_t seq);
void store_commit(struct ver *v, uint32_t psa);         /* program of v ended at unit psa */
void store_trim(uint64_t lba);
void store_drop_all_pending(void);
void store_move(uint32_t from, uint32_t to);            /* GC copy */
void store_erase(uint32_t psa);
int  store_save(const char *path);
int  store_load(const char *path);

/* ---------- ftl.c ---------- */
int  ftl_init(void);
uint32_t ftl_lookup(uint64_t lpn);                       /* psa, UNMAPPED or LOST */
uint32_t ftl_alloc_page(int stream);                     /* first unit of a fresh NAND page */
uint32_t ftl_alloc_unit(int stream);
int  ftl_commit(uint64_t lpn, uint32_t psa, uint64_t seq);  /* 1 if this version is now the newest */
void ftl_trim(uint64_t lpn, uint64_t seq);
void ftl_page_done(uint32_t psa);                        /* a host page left flight */
void ftl_idle_gc(uint64_t until);                        /* background GC while time allows */
int  ftl_free_blocks(void);
int  ftl_bkops_level(void);
void ftl_stat(FILE *f, int raw);
void ftl_dump_blocks(FILE *f);
int  ftl_die_of(uint32_t psa);
int  ftl_plane_of(uint32_t psa);
uint64_t ftl_preload(uint64_t lpn);                      /* factory write for image restore */
void ftl_tick(void);                                     /* one host unit written: logical clock */
void ftl_pad_stream(int stream);                         /* skip to the next page after a partial program */
uint32_t ftl_map_write(uint32_t mvpn, uint32_t old);     /* new unit for a translation page */
void ftl_map_gc(void);

/* the FTL as gc.c sees it: one block = 4 MB, erased as a whole */
uint32_t ftl_nblk(void);
int  ftl_blk_state(uint32_t b);                          /* B_FREE, B_OPEN, B_FULL */
int  ftl_blk_kind(uint32_t b);                           /* K_DATA, K_MAP */
uint32_t ftl_blk_valid(uint32_t b);                      /* valid units */
uint32_t ftl_blk_units(void);                            /* units per block */
uint32_t ftl_blk_erases(uint32_t b);
uint64_t ftl_blk_mtime(uint32_t b);                      /* logical time of the last write or invalidation */
int  ftl_blk_can_clean(uint32_t b);                      /* FULL data block, no host program in flight */
int  ftl_unit_valid(uint32_t b, uint32_t i);
uint64_t ftl_now(void);                                  /* logical clock: host units written so far */
void ftl_copy_unit(uint32_t b, uint32_t i);              /* move one valid unit to the GC stream */
void ftl_erase(uint32_t b);                              /* erase; the block joins the free pool */

/* ---------- gc.c (Assignment 12, Level 1) ---------- */
int  gc_pick_victim(void);         /* block to clean, -1 if none */
void gc_clean(uint32_t b);         /* copy its valid units, erase it */
int  wl_pick_free(void);           /* which free block to open next, -1 = first in the pool */
int  wl_static_victim(void);       /* cold block to move for static WL, -1 = none */

/* ---------- dftl.c ---------- */
int  dftl_init(void);
uint64_t dftl_lookup(uint64_t lpn, int dirty);           /* time the mapping is known (>= ftl_t) */
void dftl_gc_moved(uint64_t lpn);                        /* GC moved lpn: its entry must change */
void dftl_gc_done(void);                                 /* write back translation pages GC touched */
uint64_t dftl_flush(void);                               /* write back every dirty entry */
void dftl_map_moved(uint32_t mvpn, uint32_t psa);        /* a translation page moved (map block GC) */
int  dftl_enabled(void);

#endif
