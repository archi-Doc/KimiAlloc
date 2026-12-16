// Prototype of docs/PAGE_OWNERSHIP.md as measured: one page group, 16 shards of partly used Slabs.
//
// A thread owns one active Slab for each class and uses it without atomic operations. Other releases go to the Slab's state word by
// compare-and-swap; the release that reaches the threshold or the capacity takes ownership and pools the Slab or returns its page.
#include "Common.h"
#include "Medium.h"

enum { Shards = 16 };

typedef struct Region {
    struct Region *prev, *next;
    u8 *freed;
    u32 fresh, used;
} Region;

static Lock page_lock;
static Region ring = {&ring, &ring};
static Region *empty;
#define UNLINK(x) ((x)->prev->next = (x)->next, (x)->next->prev = (x)->prev)

static void before(Region *a, Region *r) {
    r->next = a;
    r->prev = a->prev;
    a->prev->next = r;
    a->prev = r;
}

static u8 *take_page(u8 *page) {
    lock(&page_lock);
    Region *r = ring.next;
    if (r == &ring) {
        r = pages(RegionSize);
        if (!r) {
            unlock(&page_lock);
            return 0;
        }
        r->freed = 0;
        r->fresh = 1;
        r->used = 0;
        before(&ring, r);
    }
    if (r == empty) empty = 0;
    u8 *p = r->freed;
    if (p)
        r->freed = LINK(p + 8);
    else
        p = (u8 *)r + 4096 * r->fresh++;
    if (++r->used == 255) UNLINK(r);
    *page = (u8)((p - (u8 *)r) >> 12);
    unlock(&page_lock);
    return p;
}

static int64_t give_page(u8 *p, u8 page) {
    lock(&page_lock);
    Region *r = (Region *)(p - 4096 * page), *v = 0;
    LINK(p + 8) = r->freed;
    r->freed = p;
    if (r->used-- == 255) before(ring.next, r);
    if (!r->used) {
        UNLINK(r);
        if (empty)
            v = r;
        else {
            empty = r;
            before(&ring, r);
        }
    }
    unlock(&page_lock);
    return v ? release_pages(v, RegionSize) : -1;
}

/* per-identity records: never freed, inherited by the next thread with the identity */
static void *volatile buckets[256];
static Lock record_lock;
static u8 *record_next, *record_end;

static void *new_record(u64 sz) {
    lock(&record_lock);
    if ((u64)(record_end - record_next) < sz) {
        u8 *p = pages(65536);
        if (!p) {
            unlock(&record_lock);
            return 0;
        }
        record_next = p;
        record_end = p + 65536;
    }
    u8 *p = record_next;
    record_next += sz;
    unlock(&record_lock);
    return p;
}

#define BUCKET(id) (&buckets[((u32)((id) >> 13) * 0x9E3779B9u) >> 24])
#define THRESHOLD(c) ((CAPACITY(c) + 7) / 8)

typedef struct Slab {
    u8 tag, page, pooled, pad;
    u16 free, bump;
    volatile u64 w;
    struct Slab *prev, *next;
} Slab;

_Static_assert(sizeof(Slab) == 32, "");
/* w: bits 0-15 head offset, 16-31 count of frees, 32 owned */
#define OWN (1ull << 32)
#define CNT(w) ((u32)((w) >> 16) & 0xffff)

typedef struct Heap {
    u64 key;
    struct Heap *next;
    Slab *active[Classes];
} Heap;

static Slab none;

static CACHE_LINE struct {
    Lock l;
    Slab *volatile h;
} pool[Shards][Classes];

static inline u32 shard(void) { return ((u32)(thread_id() >> 13) * 0x9E3779B9u) >> 28 & (Shards - 1); }

static void pop(Slab *volatile *r, Slab *s) {
    if (s->prev)
        s->prev->next = s->next;
    else
        *r = s->next;
    if (s->next) s->next->prev = s->prev;
    STORE_RELEASE(&s->pooled, (u8)0);
} /* the last access unless the caller owns s */

#define OFF(s, o) (*(u16 *)((u8 *)(s) + (o)))

static inline Heap *heap(void) {
    u64 id = thread_id();
    Heap *h = LOAD_ACQUIRE(BUCKET(id));
    while (h && h->key != id) h = h->next;
    return h;
}

static NOINLINE Heap *new_heap(void) {
    u64 id = thread_id();
    Heap *h = new_record(sizeof *h);
    if (!h) return 0;
    h->key = id;
    for (int i = 0; i < Classes; i++) h->active[i] = &none;
    void *o = LOAD_HINT(BUCKET(id));
    do h->next = o;
    while (!CAS(BUCKET(id), &o, (void *)h));
    return h;
}

static inline void *take(Slab *s, u32 w) {
    u32 o = s->free;
    if (LIKELY(o)) {
        s->free = OFF(s, o);
        return (u8 *)s + o;
    }
    o = s->bump;
    if (o) {
        s->bump = o + 2 * w <= 4096 ? o + w : 0;
        return (u8 *)s + o;
    }
    return 0;
}

static NOINLINE void *slow(Heap *h, int c) {
    if (!h && !(h = new_heap())) return 0;
    Slab *s = h->active[c];
    if (s != &none) {
        u64 w = LOAD_HINT(&s->w);
        for (;;) {
            u64 to = CNT(w) ? OWN : 0;
            if (CAS(&s->w, &w, to)) break;
        }
        if (CNT(w)) {
            s->free = (u16)w;
            return take(s, width[c]);
        }
        h->active[c] = &none;
    }
    u32 q = shard();
    s = 0;
    for (u32 i = 0; i < Shards && !s; i++, q = (q + 1) & (Shards - 1)) {
        if (!LOAD_HINT(&pool[q][c].h)) continue;
        lock(&pool[q][c].l);
        while ((s = pool[q][c].h) != 0) {
            u64 w = LOAD_ACQUIRE(&s->w);
            while (!(w & OWN) && !CAS(&s->w, &w, OWN));
            pop(&pool[q][c].h, s);
            if (!(w & OWN)) {
                s->free = (u16)w;
                break;
            }
        }
        unlock(&pool[q][c].l);
    }
    if (!s) {
        u8 i;
        s = (Slab *)take_page(&i);
        if (!s) return 0;
        s->tag = c + 1;
        s->page = i;
        s->pooled = 0;
        s->free = 0;
        s->bump = 32;
        STORE_RELEASE(&s->w, OWN);
    }
    h->active[c] = s;
    return take(s, width[c]);
}

static NOINLINE int64_t event(Slab *s, int c) { /* this release took ownership: count reached the threshold or the capacity */
    u32 cap = CAPACITY(c), q = LOAD_ACQUIRE(&s->pooled);
    q = q ? q - 1 : shard();
    lock(&pool[q][c].l);
    Slab *volatile *r = &pool[q][c].h;
    u64 w = LOAD_ACQUIRE(&s->w);
    while (CNT(w) != cap) {
        if (!s->pooled) {
            s->pooled = q + 1;
            s->prev = 0;
            if ((s->next = *r) != 0) s->next->prev = s;
            *r = s;
        }
        if (CAS(&s->w, &w, w & ~OWN)) {
            unlock(&pool[q][c].l);
            return -1;
        }
    }
    if (s->pooled) pop(r, s);
    unlock(&pool[q][c].l);
    return give_page((u8 *)s, s->page);
}

API void *kimi_alloc(u64 n) {
    if ((int64_t)n < 0) return 0;
    if (n > SmallMax) return n > MediumMax ? large_alloc(n) : medium_alloc(medium_class(n));
    int c = class_of[(n + 15) >> 4];
    Heap *h = heap();
    if (LIKELY(h != 0)) {
        void *p = take(h->active[c], width[c]);
        if (LIKELY(p != 0)) return p;
    }
    return slow(h, c);
}

API int64_t kimi_free(void *p) {
    if (!p) return -1;
    Slab *s = (Slab *)PAGE_OF(p);
    u8 t = s->tag;
    if (t >= 32) return medium_free(p, t - 32);
    if (!t) return large_free((u8 *)p - 16);
    int c = t - 1;
    u16 o = (u16)((u8 *)p - (u8 *)s);
    Heap *h = heap();
    if (h && h->active[c] == s) {
        OFF(s, o) = s->free;
        s->free = o;
        return -1;
    }
    u32 cap = CAPACITY(c), T = THRESHOLD(c);
    u64 w = LOAD_HINT(&s->w);
    for (;;) {
        OFF(s, o) = (u16)w;
        u32 m = CNT(w) + 1;
        u64 own = w & OWN;
        int ev = !own && (m == T || m == cap);
        if (CAS(&s->w, &w, (own | (ev ? OWN : 0)) | (u64)m << 16 | o)) return ev ? event(s, c) : -1;
    }
}
