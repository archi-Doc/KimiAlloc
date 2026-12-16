// What the thread cache prototypes share (ThreadCache.c, ThreadCacheA.c, ThreadCacheC.c): the ways to ask a shard, the tables of
// the classes and the medium blocks.
#pragma once
#include "Common.h"

// A Try may read a list head without holding its lock. All writers of such a head must use atomic stores as well.
#define STORE_HINT(p, v) __atomic_store_n(p, v, __ATOMIC_RELAXED)

enum { Shards = 16, SpareRegions = 4, RegionPages = 255, MediumClasses = 8 };

// How a shard is asked for blocks.
typedef enum {
    Own,  // the caller's shard: wait for locks; ask the OS only for the shard's first Region
    Try,  // another shard: do not wait, do not ask the OS
    Grow, // the caller's shard: wait, and ask the OS
    Wait  // another shard after the OS failed: wait, do not ask the OS
} How;

static int enter(Lock *l, How how) {
    if (how == Try) return try_lock(l);
    lock(l);
    return 1;
}

// Blocks in a batch: at most 4 KiB and at most 32. Tables, as in the LLVM IR, so that no path divides.
static const u8 batch_size[Classes] = {32, 32, 32, 32, 32, 32, 32, 32, 28, 25, 21, 18, 16, 14, 12, 10, 9, 8, 7, 6, 5, 4};
static const u8 slots[Classes] = {254, 127, 84, 63, 50, 42, 36, 31, 28, 25, 21, 18, 15, 14, 12, 10, 9, 8, 7, 6, 5, 4};

// ---- Medium blocks: a locked list per shard and class. A block returns to the shard that carved it, byte 1 of its page.

static CACHE_LINE struct {
    Lock lock;
    void *head;
    u8 padding[48];
} medium[Shards][MediumClasses];

static Lock carve_lock;
static u8 *carve_next, *carve_end;

static void *medium_pop(u32 q, int k) { // holds the list's lock, and releases it
    void *p = medium[q][k].head;
    if (p) STORE_HINT(&medium[q][k].head, LINK(p));
    unlock(&medium[q][k].lock);
    return p;
}

static void medium_push(u32 q, int k, void *p) {
    lock(&medium[q][k].lock);
    LINK(p) = medium[q][k].head;
    STORE_HINT(&medium[q][k].head, p);
    unlock(&medium[q][k].lock);
}

static void *medium_borrow(u32 q, int k, How how) {
    for (u32 i = 1; i <= Shards; i++) {
        u32 t = (q + i) % Shards;
        if (how == Try && !LOAD_HINT(&medium[t][k].head)) continue;
        if (!enter(&medium[t][k].lock, how)) continue;
        void *p = medium_pop(t, k);
        if (p) return p;
    }
    return NULL;
}

static NOINLINE void *medium_alloc(int k) {
    u32 q = hash_id(thread_id(), 4);
    lock(&medium[q][k].lock);
    void *p = medium_pop(q, k);
    if (p) return p;

    u64 size = 2048ull << k, carved = size < PageSize ? PageSize : size;
    lock(&carve_lock);
    if ((u64)(carve_end - carve_next) < carved) {
        u8 *region = NULL;
        if ((p = medium_borrow(q, k, Try)) || !(region = pages(RegionSize))) {
            unlock(&carve_lock);
            return p ? p : medium_borrow(q, k, Wait);
        }
        carve_next = region;
        carve_end = region + RegionSize;
    }
    u8 *start = carve_next;
    carve_next += carved;
    unlock(&carve_lock);
    *(u64 *)start = (u64)(MediumTag + k) | (u64)q << 8;
    if (size < PageSize) medium_push(q, k, start + size + 16); // the second half of the page
    return start + 16;
}

static NOINLINE int64_t medium_free(void *p, int k) {
    medium_push(PAGE_OF(p)[1], k, p);
    return -1;
}
