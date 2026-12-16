// Prototype of docs/SHARDED_LISTS.md as reviewed. It must be redesigned: memory can grow while the number of live blocks is
// bounded.
//
// Free lists in 16 shards. The word that holds a list's first block is also its lock: BUSY means that a thread is taking a block.
// A release needs one compare-and-swap. Pages never change class and never return to the OS.
#include "Common.h"

enum { Shards = 16 };

static CACHE_LINE void *volatile list[Shards][32];
static Lock region_lock;
static u8 *region_next, *region_end;

static inline u32 shard(void) { return ((u32)((u64)__builtin_frame_address(0) >> 16) * 0x9E3779B9u) >> 28; }

static void *carve(int c) { /* a null-terminated list: one page of slots, or one medium block */
    u64 sz = c < Classes ? 4096 : 1ull << (c - Classes + 11);
    if (sz < 4096) sz = 4096;
    lock(&region_lock);
    if ((u64)(region_end - region_next) < sz) {
        u8 *r = pages(RegionSize);
        if (!r) {
            unlock(&region_lock);
            return 0;
        }
        region_next = r;
        region_end = r + (RegionSize);
    }
    u8 *p = region_next;
    region_next += sz;
    unlock(&region_lock);
    u64 w, o, tag;
    if (c < Classes) {
        w = width[c];
        o = 32;
        tag = c + 1;
    } else {
        w = 1ull << (c - Classes + 11);
        o = 16;
        tag = 32 + c - Classes;
    }
    u64 n = c < Classes ? CAPACITY(c) : sz / w;
    *(u64 *)p = tag;
    for (u64 i = 0; i < n; i++) {
        u8 *b = p + o + i * w;
        if (c >= Classes) *(u64 *)(b - 16) = tag;
        LINK(b) = i + 1 < n ? b + w : 0;
    }
    return p + o;
}

static NOINLINE void *refill(u32 q, int c) { /* holds list[q][c] */
    void *h = 0;
    for (u32 i = 1; i < Shards && !h; i++) {
        void *volatile *t = &list[(q + i) % Shards][c];
        void *g = LOAD_HINT(t);
        if (g > BUSY && CAS(t, &g, (void *)0)) h = g;
    }
    if (!h) h = carve(c);
    STORE_RELEASE(&list[q][c], h ? LINK(h) : (void *)0);
    return h;
}

static NOINLINE u32 other(u32 q, int c) {
    for (;;) {
        q = (q + 1) % Shards;
        if (LOAD_HINT(&list[q][c]) != BUSY) return q;
        _mm_pause();
    }
}

API void *kimi_alloc(u64 n) {
    if ((int64_t)n < 0) return 0;
    if (n > MediumMax) return large_alloc(n);
    int c = n <= 1008 ? class_of[(n + 15) >> 4] : Classes + medium_class(n);
    u32 q = shard();
    void *h;
    while ((h = EXCHANGE(&list[q][c], BUSY)) == BUSY) q = other(q, c);
    if (!LIKELY(h != 0)) return refill(q, c);
    STORE_RELEASE(&list[q][c], LINK(h));
    return h;
}

API int64_t kimi_free(void *p) {
    if (!p) return -1;
    u8 t = *PAGE_OF(p);
    if (!t) return large_free((u8 *)p - 16);
    int c = t < 32 ? t - 1 : Classes + t - 32;
    u32 q = shard();
    void *g = LOAD_HINT(&list[q][c]);
    for (;;) {
        if (g == BUSY) {
            q = other(q, c);
            g = LOAD_HINT(&list[q][c]);
            continue;
        }
        LINK(p) = g;
        if (CAS(&list[q][c], &g, p)) return -1;
    }
}
