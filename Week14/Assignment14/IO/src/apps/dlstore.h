/*
 * dlstore.h: storing a large download (an OTA image, an app package) on the eMMC without
 * pushing the files the TV is using out of the page cache (Level 3). This header is the
 * specification.
 *
 * The downloader receives the file from the network in chunks of any size and calls
 * dl_write for each chunk, in order. The total size is known when the download starts.
 *
 *   struct dl *d = dl_open("/mnt/emmc/dl/ota.img", size, DL_WINDOW);
 *   while (chunk arrives) dl_write(d, chunk, n);
 *   rc = dl_finish(d);          0: the whole file is on NAND and was verified
 *   dl_close(d);
 *
 * Modes
 *   DL_BUFFERED   write() into the page cache, fdatasync at the end (the baseline)
 *   DL_WINDOW     write() into the page cache, but start writeback of each window early and
 *                 drop the pages of a window from the cache once they are on the device
 *                 (sync_file_range, posix_fadvise POSIX_FADV_DONTNEED)
 *   DL_DIRECT     O_DIRECT writes through the asynchronous engine of Level 1 (uio.h), several
 *                 in flight, with 4096-aligned buffers; the page cache is not used
 *
 * dl_finish returns 0 only when
 *   1. every byte given to dl_write is durable: a power cut right after dl_finish returns
 *      must not lose or change any of it (data, file size and block mapping), and
 *   2. the file read back from the device (not from the page cache) has the same CRC-32 as
 *      the bytes given to dl_write.
 * It returns -EIO if the content differs, or another -errno. The read back must not fill
 * the page cache either.
 */
#ifndef DLSTORE_H
#define DLSTORE_H
#include <stddef.h>
#include <stdint.h>

enum dl_mode { DL_BUFFERED, DL_WINDOW, DL_DIRECT };

struct dl;

struct dl *dl_open(const char *path, uint64_t size, int mode); /* NULL on error, errno set */
int dl_write(struct dl *d, const void *buf,
             size_t len);    /* 0 or -errno; buf may be reused after return */
int dl_finish(struct dl *d); /* 0, -EIO or -errno */
void dl_close(struct dl *d);
#endif
