// Medium blocks of the two Slab prototypes: one locked list per class, as measured. Sharding these lists, as ThreadCache.c does,
// came later (docs/MT_COMMON.md section 5). Pages are never returned.
#pragma once
#include "Common.h"

static CACHE_LINE struct {
    Lock l;
    void *h;
    u8 pad[48];
} medium[8];

static Lock carve_lock;
static u8 *carve_next, *carve_end;

static NOINLINE void *medium_alloc(int k) {
    lock(&medium[k].l);
    void *h = medium[k].h;
    if (h) medium[k].h = LINK(h);
    unlock(&medium[k].l);
    if (h) return h;
    u64 w = 1ull << (k + 11), sz = w < 4096 ? 4096 : w;
    lock(&carve_lock);
    if ((u64)(carve_end - carve_next) < sz) {
        u8 *r = pages(RegionSize);
        if (!r) {
            unlock(&carve_lock);
            return 0;
        }
        carve_next = r;
        carve_end = r + (RegionSize);
    }
    u8 *p = carve_next;
    carve_next += sz;
    unlock(&carve_lock);
    *(u64 *)p = 32 + k;
    if (w < 4096) {
        u8 *b = p + w + 16;
        lock(&medium[k].l);
        LINK(b) = medium[k].h;
        medium[k].h = b;
        unlock(&medium[k].l);
    }
    return p + 16;
}

static NOINLINE int64_t medium_free(void *p, int k) {
    lock(&medium[k].l);
    LINK(p) = medium[k].h;
    medium[k].h = p;
    unlock(&medium[k].l);
    return -1;
}
