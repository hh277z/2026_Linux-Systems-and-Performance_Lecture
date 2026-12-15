/*
 * hostq.h: the host queue in front of an eMMC without command queueing (cmdq=0).
 *
 * With cmdq=0 the device runs one command at a time. Every request first enters this
 * queue. When the device becomes free, emmcsim asks the policy (hostq.c) which waiting
 * request runs next and how many bytes of it. A request may run in parts: when a part
 * ends, the rest of the request enters the queue again (hq_add is called again with
 * parts > 0, off and len already advanced).
 *
 * On a real TV this is the job of the Linux block layer: the I/O scheduler (mq-deadline)
 * chooses the next request, and max_sectors_kb splits large requests. Here the policy
 * does both, inside emmcsim.
 *
 * emmcsim holds one lock around every call, so the policy needs no locking.
 * The functions must not sleep or block.
 */
#ifndef HOSTQ_H
#define HOSTQ_H
#include <stdint.h>

enum hq_op { HQ_READ, HQ_WRITE, HQ_FLUSH, HQ_TRIM };

struct hq_req {
    /* set by emmcsim: read only for the policy */
    int op;             /* enum hq_op */
    uint64_t off;       /* byte offset of the part not yet run */
    uint32_t len;       /* bytes not yet run (0 for HQ_FLUSH) */
    uint32_t total;     /* bytes of the whole request */
    uint64_t arrive_us; /* time the request first entered the queue */
    uint64_t queued_us; /* time it entered the queue this time */
    uint32_t parts;     /* parts of this request already run */
    /* free for the policy: emmcsim never reads or writes these */
    struct hq_req *next, *prev;
    uint64_t user;
};

/* Called once when emmcsim starts. */
void hq_init(void);

/* r enters the queue: a new request (parts == 0), or the rest of a request after a part
 * (parts > 0). r stays valid until hq_next returns it. */
void hq_add(struct hq_req *r, uint64_t now_us);

/* The device is free and at least one request waits. Return a waiting request, remove it
 * from the policy's own lists, and set *bytes to the number of bytes to run now:
 *   HQ_READ, HQ_WRITE, HQ_TRIM: 0 < *bytes <= r->len, a multiple of 4096 unless *bytes == r->len
 *   HQ_FLUSH: *bytes is ignored
 * If the returned pointer is not a waiting request or *bytes breaks the rule, emmcsim runs
 * the oldest waiting request whole instead and counts it in hq_bad_picks. */
struct hq_req *hq_next(uint64_t now_us, uint32_t *bytes);

#endif
