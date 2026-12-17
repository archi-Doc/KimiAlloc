// Prototype of docs/THREAD_CACHE_A2.md. ThreadCacheA2 keeps DG's 16 shards, pages, locks and per-thread lists.
//
// Only the record lookup changes. All threads may read the immutable key and next after publication.
// The thread matching the entire key owns the lists, even if many identities fall in the same bucket.
#include "Sharded.h"

enum { CentralBatches = 4 };

// ---- Data

// The first 32 bytes of a 4 KiB page. tag, page and shard do not change while the page is a Slab; the rest belongs to the holder
// of the shard's central lock, or to the thread that took the Slab out of reach (give_back).
typedef struct Slab {
    u8 tag, page; // class + 1; number of the page in its Region, written when the page is first used
    u16 used;     // slots outside the central list. With an empty free list, also the number of the next slot never used
    u16 unused0;
    u8 shard, unused1;
    struct Slab *prev, *next; // ready list
    void *free;
} Slab;

_Static_assert(sizeof(Slab) == SlabHeader, "");

// The first page of a 1 MiB Region.
typedef struct Region {
    u8 *freed; // returned pages, linked at offset 8 so that tag and page survive
    struct Region *prev, *next;
    u32 unused, used; // pages in use. Without returned pages, used + 1 is the next page never used
} Region;

// Never freed; a later thread with the same identity takes it over.
typedef struct Record {
    u64 key;
    struct Record *next;
    u64 donor;         // distance to the last donor minus one, initially zero
    u8 unused[40];     // other threads of the bucket read this line, so what every call writes is in others
    u32 room[Classes]; // blocks that active can still take: batch_size less its length, or 0 before the class is first used
    void *active[Classes];
    void *spare[Classes]; // empty or a full batch
    u8 padding[3592];
} Record;

_Static_assert(sizeof(Record) == PageSize, "");

static CACHE_LINE struct {
    Lock lock;
    u32 batches;                // how many of list are in use
    Slab *ready;                // Slabs with a free slot
    void *list[CentralBatches]; // full batches, each given up where its first block belongs
    u8 padding[48 - 8 * CentralBatches];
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

#define PUSH(head, x) ((x)->prev = NULL, (x)->next = (head), (head) ? (head)->prev = (x) : NULL, STORE_HINT(&(head), (x)))
#define REMOVE(head, x)                                                                                                            \
    ((x)->prev ? (void)((x)->prev->next = (x)->next) : STORE_HINT(&(head), (x)->next),                                             \
     (x)->next ? (x)->next->prev = (x)->prev : NULL)

// ---- Pages of a shard

static Slab *take_page(u32 q, How how) {
    if (!enter(&group[q].lock, how)) return NULL;
    Region *r = group[q].usable;
    if (!r) {
        if ((r = group[q].spare)) {
            STORE_HINT(&group[q].spare, r->next);
            group[q].spares--;
        } else {
            int may_grow = how == Grow || (how == Own && group[q].regions == 0);
            if (!may_grow || !(r = pages(RegionSize))) {
                unlock(&group[q].lock);
                return NULL;
            }
            group[q].regions++;
            r->freed = NULL;
            r->used = 0;
        }
        PUSH(group[q].usable, r);
    }
    u32 number = r->used + 1;
    Slab *s = (Slab *)r->freed;
    if (s) {
        r->freed = LINK((u8 *)s + 8); // it keeps its own number
    } else {
        s = (Slab *)((u8 *)r + (u64)PageSize * number);
        s->page = (u8)number;
    }
    r->used = number;
    if (number == RegionPages) REMOVE(group[q].usable, r);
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
            STORE_HINT(&group[q].spare, r);
            group[q].spares++;
        } else {
            victim = r;
            group[q].regions--;
        }
    }
    unlock(&group[q].lock);
    return victim ? release_pages(victim, RegionSize) : -1;
}

// ---- Central Slabs

// A batch that shard q keeps, or a list of 1 to batch_size[c] blocks from one of its Slabs, or null.
static void *fetch_from(u32 q, int c, How how, u32 *room) {
    if (!enter(&central[q][c].lock, how)) return NULL;
    u32 batches = central[q][c].batches;
    if (batches) {
        void *batch = central[q][c].list[batches - 1];
        STORE_HINT(&central[q][c].batches, batches - 1);
        unlock(&central[q][c].lock);
        *room = 0;
        return batch;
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
        s->free = NULL;
        PUSH(central[q][c].ready, s);
    }
    u32 first = s->used, end = first + batch_size[c], i = first;
    if (end > slots[c]) end = slots[c];
    void *list = NULL;
    for (void *p; i < end && (p = s->free); i++) {
        s->free = LINK(p);
        LINK(p) = list;
        list = p;
    }
    s->used = (u16)end;
    if (end == slots[c]) REMOVE(central[q][c].ready, s);
    unlock(&central[q][c].lock);

    // If more slots are needed, the free list ran out at i. The reserved slots keep the page in use after unlocking.
    for (; i < end; i++) {
        void *p = (u8 *)s + SlabHeader + i * width[c];
        LINK(p) = list;
        list = p;
    }
    *room = batch_size[c] - (end - first);
    return list;
}

static void *borrow(Record *r, u32 q, int c, How how, u32 *room) {
    for (u32 i = 0; i < Shards - 1; i++) {
        u32 d = ((u32)r->donor + i) % (Shards - 1);
        u32 t = (q + 1 + d) % Shards;
        // Try skips a shard that looks empty. Wait must look under the lock: a Region moving from spare to usable between these
        // loads would make a shard with free pages look empty.
        if (how == Try && !LOAD_HINT(&central[t][c].batches) && !LOAD_HINT(&central[t][c].ready) && !LOAD_HINT(&group[t].usable) &&
            !LOAD_HINT(&group[t].spare))
            continue;
        void *list = fetch_from(t, c, how, room);
        if (list) {
            r->donor = d;
            return list;
        }
    }
    return NULL;
}

static void *fetch(Record *r, int c, u32 *room) {
    u32 q = hash_id(thread_id(), 4);
    void *list;
    if ((list = fetch_from(q, c, Own, room))) return list;
    if ((list = borrow(r, q, c, Try, room))) return list;
    if ((list = fetch_from(q, c, Grow, room))) return list;
    return borrow(r, q, c, Wait, room);
}

// Leaves a full batch with the shard of its first block. False when the shard already keeps enough.
static int keep_batch(int c, void *batch) {
    u32 q = ((Slab *)PAGE_OF(batch))->shard;
    if (LOAD_HINT(&central[q][c].batches) == CentralBatches) return 0;
    lock(&central[q][c].lock);
    u32 batches = central[q][c].batches;
    if (batches < CentralBatches) {
        central[q][c].list[batches] = batch;
        STORE_HINT(&central[q][c].batches, batches + 1);
    }
    unlock(&central[q][c].lock);
    return batches < CentralBatches;
}

// Returns a list of at most batch_size[c] blocks. It is first cut, without a lock, into runs of blocks of one page, so that many
// threads returning blocks of one shard hold its lock only briefly.
static int64_t give_back(int c, void *list) {
    struct {
        void *head, *tail;
        u32 count;
    } run[32];

    u32 runs = 0;
    int64_t error = -1;
    while (list) {
        u8 *page = PAGE_OF(list);
        void *head = list, *tail = list;
        u32 count = 1;
        while ((list = LINK(tail)) && PAGE_OF(list) == page) {
            tail = list;
            count++;
        }
        if (count == slots[c]) {
            // Every slot is here, so the Slab is in no list and no other thread can reach it.
            int64_t e = give_page((Slab *)page);
            if (error == -1) error = e;
            continue;
        }
        run[runs].head = head;
        run[runs].tail = tail;
        run[runs++].count = count;
    }

    for (u32 i = 0; i < runs;) {
        u32 q = ((Slab *)PAGE_OF(run[i].head))->shard;
        Slab *empty = NULL;
        lock(&central[q][c].lock);
        do {
            Slab *s = (Slab *)PAGE_OF(run[i].head);
            LINK(run[i].tail) = s->free;
            s->free = run[i].head;
            if (s->used == slots[c]) PUSH(central[q][c].ready, s);
            s->used -= (u16)run[i].count;
            if (s->used == 0) {
                REMOVE(central[q][c].ready, s);
                s->next = empty;
                empty = s;
            }
        } while (++i < runs && ((Slab *)PAGE_OF(run[i].head))->shard == q);
        unlock(&central[q][c].lock);
        while (empty) {
            Slab *next = empty->next;
            int64_t e = give_page(empty);
            if (error == -1) error = e;
            empty = next;
        }
    }
    return error;
}

// ---- Records of threads

// Observed Windows thread identities are spaced 8 KiB apart. Other spacings can increase collisions.
static inline Record *volatile *record_bucket(u64 id) { return &buckets[(id >> 13) & 255]; }

static inline Record *record(void) {
    u64 id = thread_id();
    Record *r = LOAD_ACQUIRE(record_bucket(id));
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
    r->donor = 0;
    for (int c = 0; c < Classes; c++) { // pages are not zero on every platform
        r->active[c] = r->spare[c] = NULL;
        r->room[c] = 0; // the first release of the class goes to spill, which sets it
    }
    Record *volatile *bucket = record_bucket(id);
    Record *head = LOAD_HINT(bucket);
    do r->next = head;
    while (!CAS(bucket, &head, r));
    return r;
}

static NOINLINE void *refill(Record *r, int c) {
    if (!r && !(r = new_record())) return NULL;
    void *list = r->spare[c];
    if (list) {
        r->spare[c] = NULL;
        r->room[c] = 0;
    } else if (!(list = fetch(r, c, &r->room[c]))) {
        return NULL;
    }
    r->active[c] = LINK(list);
    r->room[c]++;
    return list;
}

static NOINLINE int64_t spill(Record *r, int c, void *p) {
    LINK(p) = NULL;
    if (!r && !(r = new_record())) return give_back(c, p);
    void *old = r->spare[c];
    r->spare[c] = r->active[c];
    r->active[c] = p;
    r->room[c] = batch_size[c] - 1;
    return old && !keep_batch(c, old) ? give_back(c, old) : -1;
}

// ---- Interface

API void *kimi_alloc(u64 bytes) {
    if ((int64_t)bytes < 0) return NULL;
    if (bytes > SmallMax) return bytes > MediumMax ? large_alloc(bytes) : medium_alloc(medium_class(bytes));
    int c = class_of[(bytes + 15) / 16];
    Record *r = record();
    if (LIKELY(r)) {
        void *p = r->active[c];
        if (LIKELY(p)) {
            r->active[c] = LINK(p);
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
        LINK(p) = r->active[c];
        r->active[c] = p;
        r->room[c]--;
        return -1;
    }
    return spill(r, c, p);
}
