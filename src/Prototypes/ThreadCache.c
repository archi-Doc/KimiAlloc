// Prototype of docs/THREAD_CACHE.md (the first candidate), without the batch depot of its section 9.
//
// A thread allocates from and releases to lists of its own, without atomic operations. Only when a list is empty or full does it
// exchange a batch of up to 32 blocks with the central Slabs, which are split into 16 shards. A block always returns to the shard
// of its Slab, whichever thread releases it. Lock order: central, then page group; carve_lock, then a medium list.
#include "Common.h"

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

// ---- Data

// The first 32 bytes of a 4 KiB page. tag, page and shard do not change while the page is a Slab; the rest belongs to the holder
// of the shard's central lock, or to the thread that took the Slab out of reach (give_back).
typedef struct Slab {
    u8 tag, page;   // class + 1; number of the page in its Region
    u16 used, bump; // slots outside the central list; offset of the next uncarved slot
    u8 shard, unused;
    struct Slab *prev, *next; // ready list
    void *free;
} Slab;

_Static_assert(sizeof(Slab) == SlabHeader, "");

// The first page of a 1 MiB Region.
typedef struct Region {
    struct Region *prev, *next;
    u8 *freed;       // returned pages, linked at offset 8 so that tag and page survive
    u32 fresh, used; // number of the next page never used; pages in use
} Region;

// A thread's blocks of one class: spare is empty or a full batch.
typedef struct {
    void *active, *spare;
    u64 count; // blocks in active
} Magazine;

// Never freed; a later thread with the same identity takes it over.
typedef struct Record {
    u64 key;
    struct Record *next;
    Magazine magazine[Classes];
    u64 padding[4];
} Record;

_Static_assert(sizeof(Record) % 64 == 0, "");

static CACHE_LINE struct {
    Lock lock;
    Slab *ready; // Slabs with a free slot
    u8 padding[48];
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

// Blocks in a batch: at most 4 KiB and at most 32.
static inline u32 batch(int c) { return PageSize / width[c] < 32 ? PageSize / width[c] : 32; }

// ---- Pages of a shard

static u8 *take_page(u32 q, u8 *number, How how) {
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
    u8 *page = r->freed;
    if (page)
        r->freed = LINK(page + 8);
    else
        page = (u8 *)r + (u64)PageSize * r->fresh++;
    if (++r->used == RegionPages) REMOVE(group[q].usable, r);
    *number = (u8)((page - (u8 *)r) / PageSize);
    unlock(&group[q].lock);
    return page;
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

// ---- Central Slabs

// A list of 1 to batch(c) blocks from one Slab of shard q, or null.
static void *fetch_from(u32 q, int c, How how, u64 *count) {
    if (!enter(&central[q][c].lock, how)) return NULL;
    Slab *s = central[q][c].ready;
    if (!s) {
        u8 number;
        if (!(s = (Slab *)take_page(q, &number, how))) {
            unlock(&central[q][c].lock);
            return NULL;
        }
        s->tag = (u8)(c + 1);
        s->page = number;
        s->shard = (u8)q;
        s->used = 0;
        s->bump = SlabHeader;
        s->free = NULL;
        PUSH(central[q][c].ready, s);
    }
    void *list = NULL;
    u32 taken = 0;
    while (taken < batch(c)) {
        void *p = s->free;
        if (p) {
            s->free = LINK(p);
        } else if (s->bump + width[c] <= PageSize) {
            p = (u8 *)s + s->bump;
            s->bump += width[c];
        } else {
            break;
        }
        LINK(p) = list;
        list = p;
        taken++;
    }
    s->used += (u16)taken;
    if (s->used == CAPACITY(c)) REMOVE(central[q][c].ready, s);
    unlock(&central[q][c].lock);
    *count = taken;
    return list;
}

static void *borrow(u32 q, int c, How how, u64 *count) {
    for (u32 i = 1; i < Shards; i++) {
        u32 t = (q + i) % Shards;
        // Try skips a shard that looks empty. Wait must look under the lock: a Region moving from spare to usable between these
        // loads would make a shard with free pages look empty.
        if (how == Try && !LOAD_HINT(&central[t][c].ready) && !LOAD_HINT(&group[t].usable) && !LOAD_HINT(&group[t].spare)) continue;
        void *list = fetch_from(t, c, how, count);
        if (list) return list;
    }
    return NULL;
}

static void *fetch(int c, u64 *count) {
    u32 q = hash_id(thread_id(), 4);
    void *list;
    if ((list = fetch_from(q, c, Own, count))) return list;
    if ((list = borrow(q, c, Try, count))) return list;
    if ((list = fetch_from(q, c, Grow, count))) return list;
    return borrow(q, c, Wait, count);
}

// Returns a list of at most batch(c) blocks. It is first cut, without a lock, into runs of blocks of one page, so that many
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
        if (count == CAPACITY(c)) {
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
            if (s->used == CAPACITY(c)) PUSH(central[q][c].ready, s);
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
    for (int c = 0; c < Classes; c++) r->magazine[c] = (Magazine){0}; // pages are not zero on every platform
    Record *volatile *bucket = &buckets[hash_id(id, 8)];
    Record *head = LOAD_HINT(bucket);
    do r->next = head;
    while (!CAS(bucket, &head, r));
    return r;
}

static NOINLINE void *refill(Record *r, int c) {
    if (!r && !(r = new_record())) return NULL;
    Magazine *m = &r->magazine[c];
    void *list = m->spare;
    if (list) {
        m->spare = NULL;
        m->count = batch(c);
    } else if (!(list = fetch(c, &m->count))) {
        return NULL;
    }
    m->active = LINK(list);
    m->count--;
    return list;
}

static NOINLINE int64_t spill(Record *r, int c, void *p) {
    LINK(p) = NULL;
    if (!r && !(r = new_record())) return give_back(c, p);
    Magazine *m = &r->magazine[c];
    void *old = m->spare;
    m->spare = m->active;
    m->active = p;
    m->count = 1;
    return old ? give_back(c, old) : -1;
}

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
    if (p) medium[q][k].head = LINK(p);
    unlock(&medium[q][k].lock);
    return p;
}

static void medium_push(u32 q, int k, void *p) {
    lock(&medium[q][k].lock);
    LINK(p) = medium[q][k].head;
    medium[q][k].head = p;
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

// ---- Interface

API void *kimi_alloc(u64 bytes) {
    if ((int64_t)bytes < 0) return NULL;
    if (bytes > SmallMax) return bytes > MediumMax ? large_alloc(bytes) : medium_alloc(medium_class(bytes));
    int c = class_of[(bytes + 15) / 16];
    Record *r = record();
    if (LIKELY(r)) {
        Magazine *m = &r->magazine[c];
        void *p = m->active;
        if (LIKELY(p)) {
            m->active = LINK(p);
            m->count--;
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
    if (LIKELY(r)) {
        Magazine *m = &r->magazine[c];
        if (LIKELY(m->count < batch(c))) {
            LINK(p) = m->active;
            m->active = p;
            m->count++;
            return -1;
        }
    }
    return spill(r, c, p);
}
