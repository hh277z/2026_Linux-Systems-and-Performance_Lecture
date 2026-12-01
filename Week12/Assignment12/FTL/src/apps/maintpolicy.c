/*
 * maintpolicy.c: when should the TV trim, run the OTA, and leave the eMMC
 * alone? (Assignment 12, Level 3). Read maintpolicy.h first.
 *
 * tvmaintd calls maint_decide() every 200 ms. Return M_NONE, M_START_OTA or
 * M_FSTRIM. Things to think about (lecture p.29, p.31, p.46, p.68-69):
 *   - what the eMMC still thinks is valid after files were deleted
 *   - what background GC needs from the host, and how long it takes
 *   - when the OTA can run without breaking a product rule
 */
#include "maintpolicy.h"

int maint_decide(const struct maint_view *v)
{
    /* TODO */
    (void)v;
    return M_NONE;
}
