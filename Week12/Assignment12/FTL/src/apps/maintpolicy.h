/*
 * maintpolicy.h: when should a TV do its storage maintenance? (Assignment 12, Level 3)
 *
 * tvmaintd calls maint_decide() every 200 ms with what a webOS service can
 * see, and does what it returns. The day is ncycles cycles of "standby"
 * (screen off) followed by "active" (someone is watching: app launches, EPG
 * downloads). Today's OTA can be downloaded from the first standby on.
 *
 * Product rules (lecture p.46, p.68):
 *   - OTA download and fstrim only in standby
 *   - today's OTA must be on the device before the day ends
 *   - the file system is mounted without online discard: freed blocks reach
 *     the eMMC only through fstrim
 * What the device does by itself: when nothing is sent to it for 100 ms, it
 * runs background GC until it has gc_high free blocks (like auto BKOPS, p.69).
 * When it runs out of free blocks during a write, GC runs in the foreground and
 * the write (and every read behind it) waits (p.31).
 */
#ifndef MAINTPOLICY_H
#define MAINTPOLICY_H

enum maint_action { M_NONE, M_START_OTA, M_FSTRIM };
enum ota_state { OTA_WAITING, OTA_RUNNING, OTA_DONE };

struct maint_view {
    int standby;                   /* 1 = standby, 0 = active */
    double left_s;                 /* seconds until the state changes */
    int cycle, ncycles;            /* this is cycle (1..ncycles); each cycle = standby then active */
    int bkops;                     /* device urgency 0..3, like EXT_CSD BKOPS_STATUS (p.69) */
    int free_blocks, gc_low, gc_high;
    int ota;                       /* enum ota_state */
    double ota_mb;                 /* size of today's OTA */
    double ota_last_s;             /* how long the last OTA took here (0 = none yet) */
    double deleted_mb;             /* MB the file system freed since the last fstrim */
    double since_fstrim_s;         /* seconds since the last fstrim (large if never) */
    int fstrim_running;            /* 1 while an fstrim started by you is still running */
};

/* Return one action. M_START_OTA is ignored unless ota == OTA_WAITING. */
int maint_decide(const struct maint_view *v);

#endif
