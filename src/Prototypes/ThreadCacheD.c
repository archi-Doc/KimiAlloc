// Prototype of a revision of docs/THREAD_CACHE.md that its section 9 reports on: ThreadCache.c with three changes.
//
// A central shard keeps up to four full batches beside its Slabs and passes them on as they are, under the same lock. A thread
// starts looking for free blocks at the shard it last borrowed from. New slots are linked after the central lock is released.
#include "Sharded.h"

enum { CentralBatches = 4 };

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
    u32 donor; // the shard it last borrowed from
    u8 padding[28];
} Record;

_Static_assert(sizeof(Record) % 64 == 0, "");

static CACHE_LINE struct {
    Lock lock;
    u32 batches;                // full batches in list
    Slab *ready;                // Slabs with a free slot
    void *list[CentralBatches]; // batches whose first block belongs to this shard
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

// Whether the shard looks as if it had free blocks of the class. A hint: nothing is locked.
static int seems_free(u32 q, int c) {
    return LOAD_HINT(&central[q][c].batches) || LOAD_HINT(&central[q][c].ready) || LOAD_HINT(&group[q].usable) ||
           LOAD_HINT(&group[q].spare);
}

// A batch that shard q keeps, or a list of 1 to batch_size[c] blocks from one of its Slabs, or null.
static void *fetch_from(u32 q, int c, How how, u64 *count) {
    if (!enter(&central[q][c].lock, how)) return NULL;
    if (central[q][c].batches) {
        void *list = central[q][c].list[--central[q][c].batches];
        unlock(&central[q][c].lock);
        *count = batch_size[c];
        return list;
    }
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
    *count = taken;
    return list;
}

static void *borrow(Record *r, u32 q, int c, How how, u64 *count) {
    u32 start = r->donor;
    for (u32 i = 0; i < Shards; i++) {
        u32 t = (start + i) % Shards;
        // Try skips a shard that looks empty. Wait must look under the lock: a Region moving from spare to usable between the loads
        // of seems_free would make a shard with free pages look empty.
        if (t == q || (how == Try && !seems_free(t, c))) continue;
        void *list = fetch_from(t, c, how, count);
        if (list) {
            r->donor = t;
            return list;
        }
    }
    return NULL;
}

static void *fetch(Record *r, int c, u64 *count) {
    u32 q = hash_id(r->key, 4);
    void *list;
    if ((list = fetch_from(q, c, Own, count))) return list;
    if ((list = borrow(r, q, c, Try, count))) return list;
    if ((list = fetch_from(q, c, Grow, count))) return list;
    return borrow(r, q, c, Wait, count);
}

// Gives a full batch to the shard of its first block, as it is. False when the shard keeps enough.
static int keep_batch(int c, void *list) {
    u32 q = ((Slab *)PAGE_OF(list))->shard;
    if (LOAD_HINT(&central[q][c].batches) == CentralBatches) return 0;
    lock(&central[q][c].lock);
    int kept = central[q][c].batches < CentralBatches;
    if (kept) central[q][c].list[central[q][c].batches++] = list;
    unlock(&central[q][c].lock);
    return kept;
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
    r->donor = (hash_id(id, 4) + 1) % Shards;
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
        m->count = batch_size[c];
    } else if (!(list = fetch(r, c, &m->count))) {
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
    return old && !keep_batch(c, old) ? give_back(c, old) : -1;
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
        if (LIKELY(m->count < batch_size[c])) {
            LINK(p) = m->active;
            m->active = p;
            m->count++;
            return -1;
        }
    }
    return spill(r, c, p);
}
