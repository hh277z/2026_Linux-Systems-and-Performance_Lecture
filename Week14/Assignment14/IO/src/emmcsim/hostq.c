/*
 * hostq.c: host queue policy (Level 2).
 *
 * Skeleton: one FIFO. Requests run whole, in arrival order (the same as hostq_fifo.c, and what
 * emmcsim did with cmdq=0 in the Week 14 lab). A 4 KiB read that arrives behind four
 * 512 KiB OTA writes waits for all of them.
 *
 * TODO: choose the next request and its size so that reads of the front app wait little,
 * the OTA writer keeps its throughput, and no write waits without limit while reads keep
 * coming. hostq.h lists what emmcsim gives you and the rules for hq_next.
 */
/* 현재 구현은 FIFO다. hq_add는 분할 후 남은 요청도 다시 받는다.
 * 정책을 바꿀 때는 hostq.h의 읽기 전용 필드와 정책용 필드를 구분한다. */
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
    /* 호출 시 대기 요청이 하나 이상 있다. 스켈레톤은 맨 앞 요청 전체를 선택한다. */
    struct hq_req *r = head;
    head = r->next;
    if (!head) {
        tail = NULL;
    }
    *bytes = r->len;
    return r;
}
