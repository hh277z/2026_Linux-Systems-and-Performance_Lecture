/*
 * hostq_fifo.c: the baseline host queue policy (do not modify).
 *
 * One FIFO. Requests run whole, in arrival order. This is what emmcsim did with
 * cmdq=0 in the Week 14 lab.
 */
#include "hostq.h"
#include <stddef.h>

static struct hq_req *head, *tail;

void hq_init(void)
{
    head = tail = NULL;
}

void hq_add(struct hq_req *r, uint64_t now_us)
{
    (void)now_us;
    r->next = NULL;
    if (tail) {
        tail->next = r;
    } else {
        head = r;
    }
    tail = r;
}

struct hq_req *hq_next(uint64_t now_us, uint32_t *bytes)
{
    (void)now_us;
    struct hq_req *r = head;
    head = r->next;
    if (!head) {
        tail = NULL;
    }
    *bytes = r->len;
    return r;
}
