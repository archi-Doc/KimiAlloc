// Prototype of docs/THREAD_CACHE_C.md.
//
// A thread keeps one list of at most a batch for each class, and counts the room left in it. A full list goes as it is to the
// central shard of its first block, which keeps up to four batches beside its Slabs; only when those are there is a batch returned
// to its Slabs. New slots are linked after the central lock is released. A thread remembers the shard that it last borrowed from.
// Lock order: central, then page group; carve_lock, then a medium list.
#include "Sharded.h"

enum { CentralBatches = 4 };

// ---- Data

// The first 32 bytes of a 4 KiB page. tag, page and shard do not change while the page is a Slab; the rest belongs to the holder of
// the shard's central lock, or to the thread that removed the empty Slab from ready.
typedef struct Slab {
    u8 tag, page;   // class + 1; number of the page in its Region, written when the page is first used
    u16 used, bump; // slots outside the Slab; offset of the next uncarved slot
    u8 shard, unused;
    struct Slab *prev, *next; // ready list
    void *free;
} Slab;

_Static_assert(sizeof(Slab) == SlabHeader, "");

// The first page of a 1 MiB Region.
typedef struct Region {
    u8 *freed; // returned pages, linked at offset 8 so that tag and page survive
    struct Region *prev, *next;
    u32 fresh, used; // number of the next page never used; pages in use
} Region;

// Never freed; a later thread with the same identity takes it over.
typedef struct Record {
    u64 key;
    struct Record *next;
    void *head[Classes];
    u8 room[Classes]; // blocks that head can still take: batch_size - its length
    u8 shard, donor;  // the thread's shard; the one it last borrowed from
    u8 padding[40];
} Record;

_Static_assert(sizeof(Record) == 256, "");

static CACHE_LINE struct {
    Lock lock;
    u32 batches;
    Slab *ready; // Slabs with a free slot
    void *list[CentralBatches];
    u8 padding[16];
} central[Shards][Classes];

_Static_assert(sizeof(central[0][0]) == 64, "");

static CACHE_LINE struct {
    Lock lock;
    u32 regions;
    Region *usable, *spare; // Regions with a free page; up to SpareRegions empty ones
    u32 spares;
    u8 padding[36];
} group[Shards];

_Static_assert(sizeof(group[0]) == 64, "");

static Record *volatile buckets[256];

#define PUSH(head, x) ((x)->prev = NULL, (x)->next = (head), (head) ? (head)->prev = (x) : NULL, (head) = (x))
#define REMOVE(head, x)                                                                                                            \
    ((x)->prev ? ((x)->prev->next = (x)->next) : ((head) = (x)->next), (x)->next ? (x)->next->prev = (x)->prev : NULL)

// ---- Pages of a shard

static Slab *take_page(u32 q, How how) {
    if (!enter(&group[q].lock, how)) return NULL;
    Region *r = group[q].usable;
    if (!r) {
        if ((r = group[q].spare)) {
            group[q].spare = r->next;
            group[q].spares--;
        } else {
            int may_grow = how == Grow || (how == Own && group[q].regions == 0);
            if (!may_grow || !(r = pages(RegionSize))) {
                unlock(&group[q].lock);
                return NULL;
            }
            group[q].regions++;
            r->freed = NULL;
            r->fresh = 1;
            r->used = 0;
        }
        PUSH(group[q].usable, r);
    }
    Slab *s = (Slab *)r->freed;
    if (s) {
        r->freed = LINK((u8 *)s + 8);
    } else {
        s = (Slab *)((u8 *)r + (u64)PageSize * r->fresh);
        s->page = (u8)r->fresh++;
    }
    if (++r->used == RegionPages) REMOVE(group[q].usable, r);
    unlock(&group[q].lock);
    return s;
}

static int64_t give_page(Slab *s) {
    u32 q = s->shard;
    Region *r = (Region *)((u8 *)s - (u64)PageSize * s->page), *victim = NULL;
    lock(&group[q].lock);
    LINK((u8 *)s + 8) = r->freed;
    r->freed = (u8 *)s;
    if (r->used == RegionPages) PUSH(group[q].usable, r);
    if (--r->used == 0) {
        REMOVE(group[q].usable, r);
        if (group[q].spares < SpareRegions) {
            r->next = group[q].spare;
            group[q].spare = r;
            group[q].spares++;
        } else {
            victim = r;
            group[q].regions--;
        }
    }
    unlock(&group[q].lock);
    return victim ? release_pages(victim, RegionSize) : -1;
}

// ---- Central batches and Slabs

// Whether the shard looks as if it had free blocks of the class. A hint: nothing is locked.
static int seems_free(u32 q, int c) {
    return LOAD_HINT(&central[q][c].batches) || LOAD_HINT(&central[q][c].ready) || LOAD_HINT(&group[q].usable) ||
           LOAD_HINT(&group[q].spare);
}

// Fills the thread's empty list from shard q with a batch, or with 1 to batch_size blocks of one Slab, and takes one of them; or
// null.
static void *fetch_from(Record *r, u32 q, int c, How how) {
    if (!enter(&central[q][c].lock, how)) return NULL;
    if (central[q][c].batches) {
        void *list = central[q][c].list[--central[q][c].batches];
        unlock(&central[q][c].lock);
        r->head[c] = LINK(list);
        r->room[c] = 1;
        return list;
    }
    Slab *s = central[q][c].ready;
    if (!s) {
        if (!(s = take_page(q, how))) {
            unlock(&central[q][c].lock);
            return NULL;
        }
        s->tag = (u8)(c + 1);
        s->shard = (u8)q;
        s->used = 0;
        s->bump = SlabHeader;
        s->free = NULL;
        PUSH(central[q][c].ready, s);
    }
    void *list = NULL;
    u32 taken = 0;
    for (void *p; taken < batch_size[c] && (p = s->free); taken++) {
        s->free = LINK(p);
        LINK(p) = list;
        list = p;
    }
    u32 fresh = slots[c] - s->used - taken; // slots never used, when the free list is empty
    if (fresh > batch_size[c] - taken) fresh = batch_size[c] - taken;
    u8 *start = (u8 *)s + s->bump;
    s->bump += (u16)(fresh * width[c]);
    taken += fresh;
    s->used += (u16)taken;
    if (s->used == slots[c]) REMOVE(central[q][c].ready, s);
    unlock(&central[q][c].lock);

    for (u32 i = 0; i < fresh; i++) {
        void *p = start + i * width[c];
        LINK(p) = list;
        list = p;
    }
    r->head[c] = LINK(list);
    r->room[c] = (u8)(batch_size[c] - taken + 1);
    return list;
}

static void *borrow(Record *r, int c, How how) {
    for (u32 i = 0; i < Shards; i++) {
        u32 t = (r->donor + i) % Shards;
        if (how == Try && (t == r->shard || !seems_free(t, c))) continue;
        void *p = fetch_from(r, t, c, how);
        if (p) {
            r->donor = (u8)t;
            return p;
        }
    }
    return NULL;
}

// Returns a list to its Slabs, one run of blocks of one page at a time.
static int64_t give_back(int c, void *list) {
    int64_t error = -1;
    while (list) {
        Slab *s = (Slab *)PAGE_OF(list);
        u32 q = s->shard, count = 1;
        void *head = list, *tail = list;
        while ((list = LINK(tail)) && PAGE_OF(list) == (u8 *)s) {
            tail = list;
            count++;
        }
        lock(&central[q][c].lock);
        LINK(tail) = s->free;
        s->free = head;
        if (s->used == slots[c]) PUSH(central[q][c].ready, s);
        s->used -= (u16)count;
        int empty = s->used == 0;
        if (empty) REMOVE(central[q][c].ready, s);
        unlock(&central[q][c].lock);
        if (empty) {
            int64_t e = give_page(s);
            if (error == -1) error = e;
        }
    }
    return error;
}

// ---- Records of threads

static inline Record *record(void) {
    u64 id = thread_id();
    Record *r = LOAD_ACQUIRE(&buckets[hash_id(id, 8)]);
    while (r && r->key != id) r = r->next;
    return r;
}

static NOINLINE Record *new_record(void) {
    static Lock record_lock;
    static u8 *next, *end;
    u64 id = thread_id();
    lock(&record_lock);
    if ((u64)(end - next) < sizeof(Record)) {
        u8 *p = pages(65536);
        if (!p) {
            unlock(&record_lock);
            return NULL;
        }
        next = p;
        end = p + 65536;
    }
    Record *r = (Record *)next;
    next += sizeof(Record);
    unlock(&record_lock);
    r->key = id;
    for (int c = 0; c < Classes; c++) {
        r->head[c] = NULL;
        r->room[c] = batch_size[c];
    }
    r->shard = (u8)hash_id(id, 4);
    r->donor = (r->shard + 1) % Shards;
    Record *volatile *bucket = &buckets[hash_id(id, 8)];
    Record *head = LOAD_HINT(bucket);
    do r->next = head;
    while (!CAS(bucket, &head, r));
    return r;
}

static NOINLINE void *refill(Record *r, int c) {
    if (!r && !(r = new_record())) return NULL;
    u32 q = r->shard;
    void *p;
    // A shard without Regions takes its first one, rather than borrow. Otherwise its lock is worth taking only when it seems to
    // have space.
    if ((!LOAD_HINT(&group[q].regions) || seems_free(q, c)) && (p = fetch_from(r, q, c, Own))) return p;
    if ((p = borrow(r, c, Try))) return p;
    if ((p = fetch_from(r, q, c, Grow))) return p;
    return borrow(r, c, Wait);
}

static NOINLINE int64_t spill(Record *r, int c, void *p) {
    LINK(p) = NULL;
    if (!r && !(r = new_record())) return give_back(c, p);
    void *full = r->head[c];
    r->head[c] = p;
    r->room[c] = batch_size[c] - 1;
    if (!full) return -1; // a new record
    u32 q = ((Slab *)PAGE_OF(full))->shard;
    if (LOAD_HINT(&central[q][c].batches) < CentralBatches) {
        lock(&central[q][c].lock);
        int kept = central[q][c].batches < CentralBatches;
        if (kept) central[q][c].list[central[q][c].batches++] = full;
        unlock(&central[q][c].lock);
        if (kept) return -1;
    }
    return give_back(c, full);
}

// ---- Interface

API void *kimi_alloc(u64 bytes) {
    if ((int64_t)bytes < 0) return NULL;
    if (bytes > SmallMax) return bytes > MediumMax ? large_alloc(bytes) : medium_alloc(medium_class(bytes));
    int c = class_of[(bytes + 15) / 16];
    Record *r = record();
    if (LIKELY(r)) {
        void *p = r->head[c];
        if (LIKELY(p)) {
            r->head[c] = LINK(p);
            r->room[c]++;
            return p;
        }
    }
    return refill(r, c);
}

API int64_t kimi_free(void *p) {
    if (!p) return -1;
    u8 tag = *PAGE_OF(p);
    if (tag >= MediumTag) return medium_free(p, tag - MediumTag);
    if (tag == 0) return large_free((u8 *)p - 16);
    int c = tag - 1;
    Record *r = record();
    if (LIKELY(r && r->room[c])) {
        LINK(p) = r->head[c];
        r->head[c] = p;
        r->room[c]--;
        return -1;
    }
    return spill(r, c, p);
}
