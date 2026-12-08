/* savelib.h: Level 2. How a TV service saves its settings and writes its log.
 *
 * Settings: sl_save replaces the whole settings content (at most SL_MAX bytes) in <dir>.
 *   It returns 0 only when the new content is durable. After a power cut, sl_load returns the
 *   content of the last sl_save that returned 0, or of the one that was running at the cut.
 *   Never an empty, partial or older content. You choose the files and their format in <dir>.
 *
 * Log: sl_log_append adds one record to the end of the log. It may return before the record is
 *   durable, but a record must survive a power cut once window_ms have passed since it was
 *   appended or window_bytes of later records have been appended, whichever comes first.
 *   After a power cut, sl_log_scan returns the surviving records in order, with no record
 *   missing in the middle and no damaged record.
 */
#ifndef SAVELIB_H
#define SAVELIB_H
#include <stddef.h>

#define SL_MAX 8192

int sl_save(const char *dir, const void *buf, size_t len);
int sl_load(const char *dir, void *buf, size_t cap);          /* returns the length, -1 if none */

typedef struct sl_log sl_log;
sl_log *sl_log_open(const char *path, size_t window_bytes, unsigned window_ms);
int sl_log_append(sl_log *l, const void *rec, size_t len);
int sl_log_close(sl_log *l);                                  /* makes every record durable */
/* calls cb for every surviving record in order; returns the number of records, -1 on error */
int sl_log_scan(const char *path, int (*cb)(const void *rec, size_t len, void *arg), void *arg);

#endif
