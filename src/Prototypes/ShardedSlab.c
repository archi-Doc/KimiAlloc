// Prototype of docs/SHARDED_SLAB.md as measured (on hold).
//
// Slabs in 16 shards, with a lock for each shard and class, and a page group for each shard. A thread has no state of its own:
// every allocation and release takes one lock. A block returns to the shard of its Slab.
#include "Common.h"
#include "Medium.h"

enum { Shards = 16 };

#define THRESHOLD(c) ((CAPACITY(c) + 7) / 8)

typedef struct Slab {
    u8 tag, page, shard, state;
    u16 left, bump;
    void *free;
    struct Slab *prev, *next;
} Slab;

_Static_assert(sizeof(Slab) == 32, "");

typedef struct {
    Lock l;
    u32 pad;
    Slab *head, *tail;
    void *pad2;
} Bucket;

typedef struct Region {
    struct Region *prev, *next;
    u8 *freed;
    u32 fresh, used;
} Region;

static CACHE_LINE struct {
    Bucket b[Classes];
    u8 pad[64];
} slot[Shards];

_Static_assert(sizeof slot == 768 * Shards, "");

static CACHE_LINE struct {
    Lock l;
    Region *usable, *spare;
    u8 pad[40];
    Region *volatile home;
    u8 pad2[56];
} group[Shards];

_Static_assert(sizeof group == 128 * Shards, "");

static inline u32 shard(void) { return ((u32)(thread_id() >> 13) * 0x9E3779B9u) >> 28; }

static void add_usable(u32 q, Region *r) {
    Region *u = group[q].usable, *h = group[q].home;
    if (u && u == h && r != h) {
        r->prev = h;
        r->next = h->next;
        if (h->next) h->next->prev = r;
        h->next = r;
    } else {
        r->prev = 0;
        r->next = u;
        if (u) u->prev = r;
        group[q].usable = r;
    }
}

static void drop_usable(u32 q, Region *r) {
    if (r->prev)
        r->prev->next = r->next;
    else
        group[q].usable = r->next;
    if (r->next) r->next->prev = r->prev;
}

static Slab *take_page(u32 q) {
    lock(&group[q].l);
    if (!group[q].usable && group[q].spare) {
        add_usable(q, group[q].spare);
        group[q].spare = 0;
    }
    Region *r = group[q].usable;
    if (r) {
        Slab *s = (Slab *)r->freed;
        u32 i = 0;
        if (s)
            r->freed = s->free;
        else {
            i = r->fresh++;
            s = (Slab *)((u8 *)r + 4096ull * i);
        }
        if (++r->used == 255) drop_usable(q, r);
        unlock(&group[q].l);
        if (i) s->page = (u8)i;
        return s;
    }
    unlock(&group[q].l);
    r = pages(RegionSize);
    if (!r) return 0;
    r->used = 1;
    r->fresh = 2;
    r->freed = 0;
    Slab *s = (Slab *)((u8 *)r + 4096);
    s->page = 1;
    lock(&group[q].l);
    if (!group[q].home) group[q].home = r;
    add_usable(q, r);
    unlock(&group[q].l);
    return s;
}

#define REGION(s) ((Region *)((u8 *)(s) - 4096ull * (s)->page))

static int64_t give_page(Slab *s) {
    u32 q = s->shard;
    Region *r = REGION(s), *v = 0;
    lock(&group[q].l);
    s->free = r->freed;
    r->freed = (u8 *)s;
    if (r->used == 255) add_usable(q, r);
    if (!--r->used && r != group[q].home) {
        drop_usable(q, r);
        if (group[q].spare)
            v = r;
        else
            group[q].spare = r;
    }
    unlock(&group[q].l);
    return v ? release_pages(v, RegionSize) : -1;
}

static void append(Bucket *b, Slab *s) {
    s->next = 0;
    s->prev = b->tail;
    if (b->tail)
        b->tail->next = s;
    else
        b->head = s;
    b->tail = s;
}

static void remove_slab(Bucket *b, Slab *s) {
    if (s->prev)
        s->prev->next = s->next;
    else
        b->head = s->next;
    if (s->next)
        s->next->prev = s->prev;
    else
        b->tail = s->prev;
}

static inline void *take(Slab *s, int c) {
    void *p = s->free;
    if (p) {
        s->free = LINK(p);
        s->left++;
        return p;
    }
    u32 o = s->bump;
    if (!o) return 0;
    u32 e = o + width[c];
    s->bump = e + width[c] <= 4096 ? e : 0;
    s->left++;
    return (u8 *)s + o;
}

static NOINLINE void *alloc_slow(Bucket *b, u32 q, int c) {
    Slab *s = b->head;
    if (s) {
        remove_slab(b, s);
        s->state = 1;
        s->left = THRESHOLD(c);
        if (b->head) {
            void *p = take(b->head, c);
            unlock(&b->l);
            return p;
        }
    }
    unlock(&b->l);
    s = take_page(q);
    if (!s) return 0;
    s->tag = c + 1;
    s->shard = q;
    s->state = 0;
    s->left = 1;
    s->bump = 32 + width[c];
    s->free = 0;
    lock(&b->l);
    append(b, s);
    unlock(&b->l);
    return (u8 *)s + 32;
}

static NOINLINE int64_t free_slow(Bucket *b, Slab *s, int c) {
    if (s->state) {
        s->state = 0;
        s->left = CAPACITY(c) - THRESHOLD(c);
        append(b, s);
        unlock(&b->l);
        return -1;
    }
    if (REGION(s) == group[s->shard].home && b->head == s && !s->next) {
        unlock(&b->l);
        return -1;
    }
    remove_slab(b, s);
    unlock(&b->l);
    return give_page(s);
}

API void *kimi_alloc(u64 n) {
    if ((int64_t)n < 0) return 0;
    if (n > SmallMax) return n > MediumMax ? large_alloc(n) : medium_alloc(medium_class(n));
    int c = class_of[(n + 15) >> 4], i = 0;
    u32 q0 = shard(), q = q0;
    Bucket *b;
    for (; i < Shards; i++) {
        b = &slot[q].b[c];
        if (!LOAD_HINT(&b->l) && !EXCHANGE(&b->l, 1)) break;
        q = (q + 1) & (Shards - 1);
    }
    if (i == Shards) {
        q = q0;
        b = &slot[q].b[c];
        lock(&b->l);
    }
    Slab *s = b->head;
    void *p;
    if (s && (p = take(s, c))) {
        unlock(&b->l);
        return p;
    }
    return alloc_slow(b, q, c);
}

API int64_t kimi_free(void *p) {
    if (!p) return -1;
    Slab *s = (Slab *)PAGE_OF(p);
    u8 t = s->tag;
    if (t >= 32) return medium_free(p, t - 32);
    if (!t) return large_free((u8 *)p - 16);
    int c = t - 1;
    Bucket *b = &slot[s->shard].b[c];
    lock(&b->l);
    LINK(p) = s->free;
    s->free = p;
    if (--s->left) {
        unlock(&b->l);
        return -1;
    }
    return free_slow(b, s, c);
}
