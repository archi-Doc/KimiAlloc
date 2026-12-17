// Checks that need several threads or a page layer that counts and fails. The allocator's IR is linked with the layer below, so the
// checks see what the contract shows: addresses, results and the pages held. Each check runs in a new process, because empty Regions
// left by one check would hide a leak in the next. The caller does not know a block's shard, but a group takes its first Region itself,
// so threads whose first blocks lie in different Regions use different shards.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void *kimi_alloc(size_t bytes);
int64_t kimi_free(void *block);

#define REQUIRE(x) ((x) ? (void)0 : (printf("%s:%d: %s\n", __FILE__, __LINE__, #x), fflush(stdout), ExitProcess(1)))
enum { MiB = 1 << 20, PagesError = 1234, MaxRuns = 8192 };

// ---- The page layer: remembers every run, fills it with garbage, and fails on request.

static struct { char *start; uint64_t bytes; } runs[MaxRuns];
static SRWLOCK runs_lock = SRWLOCK_INIT;
static int run_count;
static uint64_t held, held_peak;
static volatile LONG refuse_pages, refuse_release, refused_releases;

void *check_pages(uint64_t bytes) {
    if (refuse_pages) return NULL;
    char *start = VirtualAlloc(NULL, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!start) return NULL;
    memset(start, 0xA5, bytes < MiB ? bytes : MiB);
    AcquireSRWLockExclusive(&runs_lock);
    REQUIRE(run_count < MaxRuns);
    runs[run_count].start = start;
    runs[run_count++].bytes = bytes;
    held += bytes;
    if (held > held_peak) held_peak = held;
    ReleaseSRWLockExclusive(&runs_lock);
    return start;
}

int64_t check_release_pages(void *start, uint64_t bytes) {
    AcquireSRWLockExclusive(&runs_lock);
    int i = 0;
    while (i < run_count && runs[i].start != start) ++i;
    REQUIRE(i < run_count && runs[i].bytes == bytes);        // also fails for a run released twice
    runs[i] = runs[--run_count];
    if (!refuse_release) held -= bytes;
    ReleaseSRWLockExclusive(&runs_lock);
    if (refuse_release) {
        InterlockedIncrement(&refused_releases);
        return PagesError;
    }
    REQUIRE(VirtualFree(start, 0, MEM_RELEASE));
    return -1;
}

static char *run_of(void *block) {
    AcquireSRWLockShared(&runs_lock);
    char *start = NULL;
    for (int i = 0; i < run_count; ++i)
        if ((uint64_t)((char *)block - runs[i].start) < runs[i].bytes) start = runs[i].start;
    ReleaseSRWLockShared(&runs_lock);
    REQUIRE(start);
    return start;
}

// ---- Blocks that carry their size and a pattern

static uint32_t next_random(uint32_t *state) {
    *state = *state * 1664525u + 1013904223u;
    return *state >> 7;
}

static void *take(size_t size) {
    void *p = kimi_alloc(size);
    REQUIRE(p && ((uintptr_t)p & 15) == 0);
    return p;
}

static void drop(void *p) { REQUIRE(kimi_free(p) == -1); }

static void *take_marked(uint32_t size, uint32_t mark) { // size >= 8
    uint32_t *p = take(size);
    p[0] = size;
    p[1] = mark;
    memset(p + 2, (int)(mark & 255), size - 8);
    return p;
}

static void drop_marked(void *block) {
    uint32_t *p = block;
    unsigned char *data = block;
    for (uint32_t i = 8; i < p[0]; ++i) REQUIRE(data[i] == (p[1] & 255));
    drop(block);
}

static void shuffle(void **blocks, int count, uint32_t seed) {
    for (int i = count - 1; i > 0; --i) {
        int j = (int)(next_random(&seed) % (uint32_t)(i + 1));
        void *other = blocks[i];
        blocks[i] = blocks[j];
        blocks[j] = other;
    }
}

// ---- Threads that live until the end and do one thing at a time

enum { MaxActors = 32, CollisionActors = 256 + 1 };
typedef struct { HANDLE thread, go, done; void (*body)(void *); void *argument; } actor;
static actor actors[CollisionActors];

static DWORD WINAPI actor_main(void *self) {
    actor *a = self;
    for (;;) {
        WaitForSingleObject(a->go, INFINITE);
        a->body(a->argument);
        SetEvent(a->done);
    }
}

static void start_actors(int count) {
    for (int i = 0; i < count; ++i) {
        actors[i].go = CreateEventW(NULL, FALSE, FALSE, NULL);
        actors[i].done = CreateEventW(NULL, FALSE, FALSE, NULL);
        actors[i].thread = CreateThread(NULL, 0, actor_main, &actors[i], 0, NULL);
        REQUIRE(actors[i].go && actors[i].done && actors[i].thread);
    }
}

static void begin(int i, void (*body)(void *), void *argument) {
    actors[i].body = body;
    actors[i].argument = argument;
    SetEvent(actors[i].go);
}

static void finish(int i) { WaitForSingleObject(actors[i].done, INFINITE); }

static void on(int i, void (*body)(void *), void *argument) {
    begin(i, body, argument);
    finish(i);
}

static void take_one(void *result) { *(void **)result = take(1000); }
static void drop_one(void *block) { drop(block); }

// Starts the actors and returns two of them that use different shards. Their first blocks stay allocated.
static void different_shards(int *first, int *second) {
    start_actors(MaxActors);
    void *block[MaxActors];
    for (int i = 0; i < MaxActors; ++i) on(i, take_one, &block[i]);
    *first = 0;
    *second = 0;
    for (int i = 1; i < MaxActors && !*second; ++i)
        if (run_of(block[i]) != run_of(block[0])) *second = i;
    REQUIRE(*second);
}

typedef struct { void **blocks; int count; uint32_t size; } share; // size 0: 8 to 1,000 bytes
static void take_share(void *argument) {
    share *s = argument;
    uint32_t state = (uint32_t)(uintptr_t)s;
    for (int i = 0; i < s->count; ++i) s->blocks[i] = take_marked(s->size ? s->size : 8 + next_random(&state) % 993, next_random(&state));
}

static void drop_share(void *argument) {
    share *s = argument;
    for (int i = 0; i < s->count; ++i) drop_marked(s->blocks[i]);
}

// ---- Checks

static const uint16_t widths[22] = {16,  32,  48,  64,  80,  96,  112, 128, 144, 160, 192,
                                    224, 256, 288, 336, 400, 448, 496, 576, 672, 800, 1008};
static int capacity_of(int width) { return 4064 / width; }
static int batch_of(int width) { return 4096 / width < 32 ? 4096 / width : 32; }

// Every small size and both sides of every larger boundary: three live blocks each, released by another thread.
static void sizes(void) {
    static void *blocks[4096];
    int count = 0;
    for (uint32_t size = 8; size <= 1009; ++size) for (int i = 0; i < 3; ++i) blocks[count++] = take_marked(size, size * 7 + (uint32_t)i);
    for (uint32_t bytes = 2048; bytes <= MiB; bytes *= 2)
        for (uint32_t size = bytes - 17; size <= bytes - 15; ++size)
            for (int i = 0; i < 3; ++i) blocks[count++] = take_marked(size, size * 7 + (uint32_t)i);
    for (uint32_t size = 0; size < 8; ++size) drop(take(size));
    start_actors(1);
    share all = {blocks, count, 0};
    on(0, drop_share, &all);
}

// Every count around a batch, enough times that losing one block in a round adds two Regions. Nothing else runs in the process, so the
// pages held stay exactly the same. A thread keeps two batches and a shard may keep four, so the last two counts reach the Slabs.
static void batches(void) {
    void *blocks[7 * 32 + 1];
    for (int c = 0; c < 22; ++c) {
        uint32_t width = widths[c];
        int n = batch_of((int)width), counts[] = {1, n, n + 1, 2 * n, 2 * n + 1, 3 * n + 1, 6 * n + 1, 7 * n + 1};
        for (int k = 0; k < 8; ++k) {
            int count = counts[k];
            for (int i = 0; i < count; ++i) blocks[i] = take_marked(width, (uint32_t)(i + k));
            for (int i = 0; i < count; ++i) drop_marked(blocks[i]);
            uint64_t before = held;
            for (int round = 510 * capacity_of((int)width); round > 0; --round) {
                for (int i = 0; i < count; ++i) blocks[i] = take(width);
                for (int i = 0; i < count; ++i) drop(blocks[i]);
            }
            REQUIRE(held == before);
        }
    }
}

// Include a short final batch (16-byte slots reach 254) and classes where even the first batch exceeds capacity.
static void slab_limits(void) {
    void *blocks[256];
    for (int c = 0; c < 22; ++c) {
        int capacity = capacity_of(widths[c]);
        for (int i = 0; i <= capacity; ++i) {
            blocks[i] = take_marked(widths[c], (uint32_t)i);
            REQUIRE(((uintptr_t)blocks[i] / 4096 == (uintptr_t)blocks[0] / 4096) == (i < capacity));
        }
        for (int i = 0; i <= capacity; ++i) {
            REQUIRE(((uint32_t *)blocks[i])[1] == (uint32_t)i);
            drop_marked(blocks[i]);
        }
    }
}

// The first refill issues slots 31 down to 0. Return only slots 4 down to 0 to the central list, using another shard's blocks
// to push them out of the releasing thread's cache. Starting new slots at 27 instead of 32 would overwrite live blocks.
// The batch with the five blocks begins with a block of b's shard. Six batches released before it fill the releasing thread's cache
// and what b's shard may keep, so that this batch is taken apart.
static void mixed_refill(void) {
    int a, b;
    different_shards(&a, &b);
    void *blocks[63], *other[6 * 32 + 60];
    share first = {blocks, 32, 64}, both = {other, 6 * 32 + 60, 64}, ahead = {other, 6 * 32, 64}, filler = {other + 6 * 32, 60, 64};
    on(a, take_share, &first);
    on(b, take_share, &both);
    drop_share(&ahead);
    for (int i = 0; i < 27; ++i) memset(blocks[i], i + 1, 64);
    for (int i = 27; i < 32; ++i) drop_marked(blocks[i]);
    drop_share(&filler);
    share rest = {blocks + 27, 36, 64};
    on(a, take_share, &rest);
    for (int i = 0; i < 63; ++i) {
        REQUIRE((uintptr_t)blocks[i] / 4096 == (uintptr_t)blocks[0] / 4096);
        for (int j = 0; j < i; ++j) REQUIRE(blocks[i] != blocks[j]);
    }
    for (int i = 0; i < 27; ++i) {
        for (int j = 0; j < 64; ++j) REQUIRE(((uint8_t *)blocks[i])[j] == i + 1);
        drop(blocks[i]);
    }
    drop_share(&rest);
}

// Fill two Regions. Flush the first to the spare list, then fill it with another class while the page layer refuses growth.
// Its recycled pages are taken in reverse order, so their original page numbers differ from the number now in use.
// The shard may keep four batches: the first 24 blocks released are single ones of pages in the second Region that stay in use.
static void recycled_pages(void) {
    enum { Pages = 255, PerRegion = Pages * 4, Singles = PerRegion + 8, Kept = 24 };
    void *blocks[2 * PerRegion], *reused[Pages * 5];
    for (int i = 0; i < 2 * PerRegion; ++i) blocks[i] = take_marked(1000, (uint32_t)i);
    char *first = run_of(blocks[0]);
    REQUIRE(run_of(blocks[PerRegion]) != first);
    for (int i = 0; i < Kept; ++i) drop_marked(blocks[Singles + 4 * i]);
    for (int i = 0; i < Singles; ++i) drop_marked(blocks[i]);
    refuse_pages = 1;
    for (int i = 0; i < Pages * 5; ++i) {
        reused[i] = take_marked(800, (uint32_t)i);
        REQUIRE(run_of(reused[i]) == first);
    }
    REQUIRE(kimi_alloc(800) == NULL);
    for (int i = 0; i < Pages * 5; ++i) drop_marked(reused[i]);
    for (int i = Singles; i < 2 * PerRegion; ++i)
        if (i % 4 || i >= Singles + 4 * Kept) drop_marked(blocks[i]);
    refuse_pages = 0;
}

// Each actor took a full page of four 1,000-byte blocks, including the three in its cache. Exhaust all other pages twice.
// The second scan starts at the previous donor and must wrap to find earlier shards. No Region can go away between scans.
static void borrow_all(void) {
    int a, b;
    different_shards(&a, &b);
    int pages = (int)(held / MiB) * 255 - MaxActors;
    static void *blocks[MaxActors * 255 * 5];
    share all = {blocks, pages * capacity_of(800), 800};
    refuse_pages = 1;
    for (int round = 0; round < 2; ++round) {
        on(a, take_share, &all);
        on(a, drop_share, &all);
    }
    refuse_pages = 0;
}

// Batches with blocks of two shards, in several orders, and returned by several threads at once.
static void shards(void) {
    enum { Each = 4000, Workers = 8 };
    static void *blocks[2 * Each];
    static const uint32_t sizes_used[] = {16, 64, 128, 144, 300, 1000};
    int a, b;
    different_shards(&a, &b);
    uint64_t settled = 0;
    int apart = 0;
    for (int round = 0; round < 60; ++round) {
        uint32_t size = sizes_used[round % 6];
        share from_a = {blocks, Each, size}, from_b = {blocks + Each, Each, size};
        begin(a, take_share, &from_a);
        begin(b, take_share, &from_b);
        finish(a);
        finish(b);
        apart += run_of(blocks[Each / 2]) != run_of(blocks[Each + Each / 2]);
        shuffle(blocks, 2 * Each, (uint32_t)round + 1);
        share part[Workers];
        for (int w = 0; w < Workers; ++w) part[w] = (share){blocks + w * (2 * Each / Workers), 2 * Each / Workers, size};
        for (int w = 0; w < Workers; ++w) begin(w + 4, drop_share, &part[w]);
        for (int w = 0; w < Workers; ++w) finish(w + 4);
        if (round == 29) settled = held_peak;
    }
    REQUIRE(apart >= 50);                                    // a thread may also borrow, or get a batch of mixed blocks
    REQUIRE(held_peak <= settled + 2 * MiB);
}

// All blocks of each page return together, in three orders, where a page holds no more than a batch; the pages then serve another class.
// The four batches that a shard may keep come first, from consecutive pages: the blocks taken after the two batches in the cache.
static void whole_pages(void) {
    static void *blocks[255 * 31];
    for (int c = 7; c < 22; ++c) {
        int width = widths[c], capacity = capacity_of(width), count = 200 * capacity;
        for (int order = 0; order < 3; ++order) {
            void *cached[2 * 32], *kept[4 * 32];
            int n = batch_of(width);
            for (int i = 0; i < 2 * n; ++i) cached[i] = take_marked((uint32_t)width, (uint32_t)i);
            for (int i = 0; i < 4 * n; ++i) kept[i] = take_marked((uint32_t)width, (uint32_t)i);
            for (int i = 0; i < count; ++i) blocks[i] = take_marked((uint32_t)width, (uint32_t)i);
            for (int i = 0; i < 4 * n; ++i) drop_marked(kept[i]);
            for (int i = 0; i < 2 * n; ++i) drop_marked(cached[i]);
            if (order == 1) for (int i = 0; i < count / 2; ++i) {
                void *other = blocks[i];
                blocks[i] = blocks[count - 1 - i];
                blocks[count - 1 - i] = other;
            }
            if (order == 2) shuffle(blocks, count, (uint32_t)c);
            for (int i = 0; i < count; ++i) drop_marked(blocks[i]);
        }
    }
    // One class at a time used 200 pages and those of six batches. Besides them the two batches of each class in the cache, 430 blocks,
    // can hold a page each, and the four that the shard keeps at most five pages a class: 3 Regions and a page run of records. Had the
    // pages not become free for other classes, 15 classes would hold 12 Regions.
    REQUIRE(held < 4 * MiB);
}

// Thread A releases what thread B allocates next, in the same shards each time.
static void handover(void) {
    enum { Count = 20000 };
    static void *blocks[Count];
    start_actors(2);
    uint64_t settled = 0;
    for (int round = 0; round < 20; ++round) {
        share all = {blocks, Count, round % 2 ? 1000 : 64};
        on(1, take_share, &all);
        on(0, drop_share, &all);
        if (round == 3) settled = held;
    }
    REQUIRE(held <= settled);
}

static uint32_t short_size; // 0: 8 to 1,000 bytes
static DWORD WINAPI short_lived(void *argument) {
    int count = (int)(uintptr_t)argument;
    void **blocks = malloc((size_t)count * sizeof(void *));
    REQUIRE(blocks);
    share all = {blocks, count, short_size};
    take_share(&all);
    shuffle(blocks, count, GetCurrentThreadId());
    drop_share(&all);
    free(blocks);
    return 0;
}

// Threads one after another, which leave their caches to later threads with the same identity.
static void sequence(int threads, int count) {
    for (int i = 0; i < threads; ++i) {
        HANDLE thread = CreateThread(NULL, 0, short_lived, (void *)(uintptr_t)count, 0, NULL);
        REQUIRE(thread);
        WaitForSingleObject(thread, INFINITE);
        CloseHandle(thread);
    }
}

static void inherited(void) {
    sequence(1000, 200);
    REQUIRE(held <= 32 * MiB);
}

// More live identities than buckets. Even behind a newer record, each thread must find its own list.
// Release and retake in the same order: threads sharing a list by mistake would get each other's blocks.
static void record_collisions(void) {
    void *blocks[CollisionActors];
    uintptr_t addresses[CollisionActors];
    start_actors(CollisionActors);
    for (int i = 0; i < CollisionActors; ++i) {
        on(i, take_one, &blocks[i]);
        addresses[i] = (uintptr_t)blocks[i];
        for (int j = 0; j < i; ++j) REQUIRE(addresses[j] != addresses[i]);
    }
    for (int i = 0; i < CollisionActors; ++i) on(i, drop_one, blocks[i]);
    for (int i = 0; i < CollisionActors; ++i) {
        on(i, take_one, &blocks[i]);
        REQUIRE((uintptr_t)blocks[i] == addresses[i]);
    }
    for (int i = 0; i < CollisionActors; ++i) on(i, drop_one, blocks[i]);
}

// Space that one thread freed serves the next one, although it uses another shard.
static void other_shards(void) {
    sequence(32, 20000);
    REQUIRE(held <= 64 * MiB);
}

// The same for medium blocks, whose pages are never returned: one thread needs 13 Regions.
static DWORD WINAPI short_medium(void *unused) {
    (void)unused;
    void *blocks[100];
    for (int i = 0; i < 100; ++i) blocks[i] = take_marked(100000, (uint32_t)i);
    for (int i = 0; i < 100; ++i) drop_marked(blocks[i]);
    return 0;
}

static void medium_shards(void) {
    for (int i = 0; i < 40; ++i) {
        HANDLE thread = CreateThread(NULL, 0, short_medium, NULL, 0, NULL);
        REQUIRE(thread);
        WaitForSingleObject(thread, INFINITE);
        CloseHandle(thread);
    }
    REQUIRE(held <= 16 * MiB);
}

// A page holds two blocks of the smallest medium class: 4,096 of them take 8 MiB, and would take 16 if the second half were lost.
static void medium_halves(void) {
    void *blocks[4096];
    for (int i = 0; i < 4096; ++i) blocks[i] = take_marked(2000, (uint32_t)i);
    REQUIRE(held <= 10 * MiB);
    for (int i = 0; i < 4096; ++i) drop_marked(blocks[i]);
}

// Threads take and release large runs at once, and often find the word of the kept run busy. In the end only that run is left.
static void churn_large(void *unused) {
    (void)unused;
    for (int i = 0; i < 20000; ++i) drop(take(300000));
}

static void large_runs(void) {
    start_actors(4);
    uint64_t before = held;
    for (int i = 0; i < 4; ++i) begin(i, churn_large, NULL);
    for (int i = 0; i < 4; ++i) finish(i);
    REQUIRE(held <= before + 1 * MiB);
}

// Threads make their records at the same moment. One record exists before, so that they share one area instead of mapping one each.
static volatile LONG arrived, released;
static void first_call(void *argument) {
    InterlockedIncrement(&arrived);
    while (!released) YieldProcessor();
    take_share(argument);
}

static void simultaneous_start(void) {
    static void *blocks[MaxActors][50];
    share part[MaxActors];
    drop(take(8));
    start_actors(MaxActors);
    for (int i = 0; i < MaxActors; ++i) {
        part[i] = (share){blocks[i], 50, 0};
        begin(i, first_call, &part[i]);
    }
    while (arrived < MaxActors) Sleep(0);
    released = 1;
    for (int i = 0; i < MaxActors; ++i) finish(i);
    for (int i = 0; i < MaxActors; ++i) on(i, drop_share, &part[i]);
}

// Live blocks are bounded, so the pages held must be too.
static struct { void *volatile slot[64]; size_t size, pairs; } channel;
static void consume(void *unused) {
    (void)unused;
    for (size_t i = 0; i < 10 * channel.pairs; ++i) {
        void *p;
        while (!(p = channel.slot[i % 64])) YieldProcessor();
        channel.slot[i % 64] = NULL;
        drop(p);
        drop(take(channel.size));
    }
}

// At most 66 blocks live at once: 64 in the slots and one with each thread. They are taken first, so that the peak after the first
// pairs does not depend on how far the producer was ahead.
static void flow(size_t size, size_t pairs) {
    void *most[66];
    for (int i = 0; i < 66; ++i) most[i] = take(size);
    for (int i = 0; i < 66; ++i) drop(most[i]);
    channel.size = size;
    channel.pairs = pairs;
    start_actors(1);
    begin(0, consume, NULL);
    uint64_t first = 0;
    for (size_t i = 0; i < 10 * pairs; ++i) {
        while (channel.slot[i % 64]) YieldProcessor();
        channel.slot[i % 64] = take(size);
        if (i == pairs) first = held_peak;
    }
    finish(0);
    REQUIRE(held_peak <= first + 2 * MiB);
}

static void refused(void *unused) {
    (void)unused;
    REQUIRE(!kimi_alloc(24) && !kimi_alloc(1000) && !kimi_alloc(5000) && !kimi_alloc(300000) && !kimi_alloc(2 * MiB));
}

static void take_until_null(void *unused) {
    (void)unused;
    static void *mine[4 * 255 * 4];
    int n = 0;
    while (n < 4 * 255 * 4) {
        void *p = kimi_alloc(1000);
        if (!p) break;
        mine[n++] = p;
    }
    REQUIRE(n == 4 * 255 * 4);                               // four times what this thread's own Region can hold
    while (n) drop(mine[--n]);
}

static void drop_without_record(void *argument) {
    void **blocks = argument;
    REQUIRE(!kimi_alloc(24));
    for (int i = 0; i < 100; ++i) drop(blocks[i]);
}

// Each thread stays alive, so that it keeps its identity and its record.
static DWORD WINAPI use_record(void *result) {
    *(void *volatile *)result = kimi_alloc(24);
    Sleep(INFINITE);
    return 0;
}

// The layer has no pages: null, releases still work, and the allocator recovers.
static void no_pages(void) {
    refuse_pages = 1;
    refused(NULL);
    refuse_pages = 0;
    int a, b;
    different_shards(&a, &b);
    static void *blocks[6000];
    share many = {blocks, 6000, 1000};
    on(a, take_share, &many);
    on(a, drop_share, &many);                                // a's shard now has free pages
    void *loose[100];
    for (int i = 0; i < 100; ++i) loose[i] = take(i % 2 ? 24 : 5000);
    refuse_pages = 1;
    void *volatile got = NULL;
    for (int threads = 0;; ++threads) {                      // until a thread gets no record, while a's shard has free pages
        REQUIRE(threads < 200);
        got = (void *)&got;
        HANDLE user = CreateThread(NULL, 0, use_record, (void *)&got, 0, NULL);
        REQUIRE(user);
        while (got == (void *)&got) Sleep(0);
        if (!got) break;
    }
    HANDLE thread = CreateThread(NULL, 0, (LPTHREAD_START_ROUTINE)(void *)drop_without_record, loose, 0, NULL);
    REQUIRE(thread);
    WaitForSingleObject(thread, INFINITE);
    on(b, take_until_null, NULL);                             // b reaches the pages of a's shard
    refuse_pages = 0;
    on(b, take_share, &many);
    on(b, drop_share, &many);
}

// The layer fails to release a run: the release that met it reports the error once, and everything else goes on. Blocks released in the
// order in which they were taken return whole pages at once; in random order, a page returns with its last block.
static void no_release(void) {
    enum { Count = 20 * 255 * 4 };
    static void *blocks[Count];
    share all = {blocks, Count, 1000};
    for (int scattered = 0; scattered < 2; ++scattered) {
        take_share(&all);
        if (scattered) shuffle(blocks, Count, 5);
        refuse_release = 1;
        LONG before = refused_releases;
        for (int i = 0; i < Count; ++i) {
            LONG refused_before = refused_releases;
            REQUIRE(kimi_free(blocks[i]) == (refused_releases == refused_before ? -1 : PagesError));
        }
        REQUIRE(refused_releases > before);
        refuse_release = 0;
    }
    refuse_release = 1;
    void *large = take(2 * MiB);
    REQUIRE(kimi_free(large) == PagesError);
    refuse_release = 0;
    take_share(&all);
    drop_share(&all);
}

// The layer has no pages while the mover's shard always has free ones, in a Region that goes between empty and used. Another thread must
// find them. It misses them only if each of its two looks meets a move, so the time between the two moves of a turn varies, and every
// other class tries once. A try that succeeds keeps a page, so the next one needs a new Region.
// All earlier Regions are full of pages in use. The mover's cache holds two whole pages of them, and 16 single blocks of others go
// first, so that a shard that keeps four batches has them. The page that the mover takes besides returns to the new Region.
static volatile LONG turns, stop;
static void *volatile gift;
static void keep_region_moving(void *unused) {
    (void)unused;
    enum { Cached = 8, Singles = 16, Page = 4, All = Cached + Singles + Page };
    static void *p[All];
    for (int i = 0; i < Cached + Singles; ++i) {
        p[i] = take(1000);                                   // later calls get the same blocks, free since the last turn
        if (!gift && i >= Cached) for (int j = 0; j < 3; ++j) take(1000);
    }
    int regions = run_count;
    do {
        if (!gift) gift = take(1000);
        p[All - Page] = take(1000);
    } while (run_count == regions);
    for (int i = 1; i < Page; ++i) p[All - Page + i] = take(1000);
    for (;;) {
        for (int i = Cached; i < All; ++i) drop(p[i]);
        for (int i = 0; i < Cached; ++i) drop(p[i]);
        InterlockedIncrement(&turns);
        if (stop) break;
        for (int i = 0; i < All; ++i) p[i] = take(1000);
        for (volatile LONG wait = turns % 256; wait > 0; --wait) {}
    }
}

static uint32_t wanted;
static void take_wanted(void *result) { *(void **)result = kimi_alloc(wanted); }
static void release_gift(void *unused) {
    (void)unused;
    drop(gift);                                              // makes a record
}

static void wait_for_pages(void) {
    start_actors(2);
    for (int c = 0; c < 21; ++c) {                           // the last class is the mover's
        turns = stop = refuse_pages = 0;
        begin(0, keep_region_moving, NULL);
        while (turns < 50) YieldProcessor();
        refuse_pages = 1;
        if (c == 0) on(1, release_gift, NULL);
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        for (LONGLONG i = now.QuadPart % 400; i > 0; --i) YieldProcessor();
        void *p = NULL;
        wanted = widths[c];
        on(1, take_wanted, &p);
        stop = 1;
        finish(0);
        REQUIRE(p);
    }
}

// ---- What a shard keeps of the batches given up

static struct { void *blocks[600000]; int count; } pile[2];  // blocks taken until the layer had no pages
static uint32_t pile_size;
static void take_all(void *argument) {
    int which = (int)(intptr_t)argument;
    int n = 0;
    for (uint32_t *p; (p = kimi_alloc(pile_size)); pile[which].blocks[n++] = p) {
        REQUIRE(n < 600000);
        memset(p, which + 1, pile_size);
        p[0] = pile_size;
        p[1] = (uint32_t)n;
    }
    pile[which].count = n;
}

static void drop_pile(void *argument) {                      // skips the blocks that another thread released
    int which = (int)(intptr_t)argument;
    for (int i = 0; i < pile[which].count; ++i) {
        uint32_t *p = pile[which].blocks[i];
        if (!p) continue;
        REQUIRE(p[0] == pile_size && p[1] == (uint32_t)i);   // a block given twice would have the later number
        for (uint32_t j = 8; j < pile_size; ++j) REQUIRE(((uint8_t *)p)[j] == which + 1);
        drop(p);
    }
}

typedef struct { int count, step; } part;
static void drop_part(void *argument) {
    part *t = argument;
    for (int i = 0; i < t->count; ++i) {
        REQUIRE(i * t->step < pile[0].count);
        drop(pile[0].blocks[i * t->step]);
        pile[0].blocks[i * t->step] = NULL;
    }
}

static void free_regions(void) {                             // three empty Regions and no more pages
    static void *blocks[3 * 255 * 4];
    share all = {blocks, 3 * 255 * 4, 1000};
    start_actors(4);
    on(3, take_share, &all);
    on(3, drop_share, &all);
    for (int i = 0; i < 3; ++i) {                            // records. Four blocks are a batch, so the caches stay empty
        share batch = {blocks, 4, 1000};
        on(i, take_share, &batch);
        drop_share(&batch);
    }
    refuse_pages = 1;
}

// One thread takes every free block of a class. Another releases its own two batches and k more, and a third gets exactly the k back.
static void kept(int k) {
    free_regions();
    for (int c = 0; c < 22; ++c) {
        int n = batch_of(widths[c]);
        pile_size = widths[c];
        on(0, take_all, (void *)0);
        on(1, drop_part, &(part){(2 + k) * n, 1});
        on(2, take_all, (void *)1);
        REQUIRE(pile[1].count == k * n);
        on(2, drop_pile, (void *)1);
        on(0, drop_pile, (void *)0);
    }
}

// The number of blocks that comes with a kept batch. Actor 2 gets a batch, takes one block of it and releases n + 2: its first list is
// full after one of them, its second after n more, so that it gives up exactly one full batch. With a wrong number it would give up
// none, or one of another length. A page with fewer slots than a batch gives a short list where no batch is kept, so such a class is
// left out. With own, that batch is the spare one: actor 2 first releases two batches of its own and takes the last released one back.
static void take_first(void *result) { *(void **)result = take(pile_size); }
static void batch_count(int own) {
    free_regions();
    for (int c = 0; c < 22; ++c) {
        int n = batch_of(widths[c]);
        if (capacity_of(widths[c]) < n) continue;
        pile_size = widths[c];
        on(0, take_all, (void *)0);
        on(1, drop_part, &(part){3 * n, 1});                 // two batches stay with actor 1
        void *taken[33];
        int next = 3 * n, count = own ? n + 1 : 1;
        for (int i = 0; i < (own ? 2 * n : 0); ++i, ++next) {
            on(2, drop_one, pile[0].blocks[next]);
            pile[0].blocks[next] = NULL;
        }
        for (int i = 0; i < count; ++i) on(2, take_first, &taken[i]);
        for (int i = 0; i < n + 2; ++i, ++next) {
            on(2, drop_one, pile[0].blocks[next]);
            pile[0].blocks[next] = NULL;
        }
        on(1, take_all, (void *)1);
        REQUIRE(pile[1].count == (own ? 4 : 3) * n);         // actor 1's own two, those before in the shard, and the one given up
        for (int i = 0; i < count; ++i) on(2, drop_one, taken[i]);
        on(1, drop_pile, (void *)1);
        on(0, drop_pile, (void *)0);
    }
}

// Threads give up and take batches of one class at the same time, so that some find a shard full only under its lock. No page is added
// and no other class takes one: in the end, the threads together must get as many blocks as before. Not for 1,000 bytes, of which actor 3
// has blocks in its cache.
static void give_and_take(void *argument) {
    share *s = argument;
    uint32_t state = (uint32_t)(uintptr_t)s->blocks;
    int live = s->count;
    for (int turn = 0; turn < 3000; ++turn) {
        int count = 1 + (int)(next_random(&state) % (12u * (uint32_t)batch_of((int)s->size)));
        while (count-- && live) drop(s->blocks[--live]);
        for (void *p; live < s->count && (p = kimi_alloc(s->size)); ) s->blocks[live++] = p;
    }
    while (live) drop(s->blocks[--live]);
}

static int taken_again;
static void take_again(void *unused) {
    (void)unused;
    while (kimi_alloc(pile_size)) ++taken_again;
}

static void conserved(int size) {
    free_regions();                                          // also the records of actors 0 to 3
    pile_size = (uint32_t)size;
    on(0, take_all, (void *)0);
    static void *copies[4][200000];
    int count = pile[0].count / 4;
    REQUIRE(count <= 200000);
    share quarter[4];
    for (int i = 0; i < 4; ++i) {
        memcpy(copies[i], pile[0].blocks + i * count, (size_t)count * sizeof(void *));
        quarter[i] = (share){copies[i], count, (uint32_t)size};
    }
    for (int i = 0; i < 4; ++i) begin(i, give_and_take, &quarter[i]);
    for (int i = 0; i < 4; ++i) finish(i);
    for (int i = 0; i < 4; ++i) on(i, take_again, NULL);
    REQUIRE(taken_again == 4 * count);
}

// Batches hold single blocks of pages whose other blocks are released. Another class may use every free page, but none of these.
static void kept_pages(void) {
    free_regions();
    static const uint32_t some[] = {16, 64, 144, 448};
    for (int i = 0; i < 4; ++i) {
        pile_size = some[i];
        int n = batch_of((int)pile_size);
        on(0, take_all, (void *)0);
        on(1, drop_part, &(part){6 * n, capacity_of((int)pile_size) + 1});
        on(0, drop_pile, (void *)0);
        pile_size = 800;
        on(2, take_all, (void *)1);
        REQUIRE(pile[1].count > 0);
        pile_size = some[i];
        on(1, take_all, (void *)0);
        REQUIRE(pile[0].count >= 6 * n);                     // its own two batches and the shards' four
        pile_size = 800;
        on(2, drop_pile, (void *)1);
        pile_size = some[i];
        on(1, drop_pile, (void *)0);
    }
}

// The only free blocks are three batches, of which the mover always takes two and returns them. Another thread must get a block.
// Where a shard keeps no batches, they are whole free pages, and wait_for_pages tells more.
static void move_batches(void *unused) {
    (void)unused;
    void *p[16];
    for (int i = 0; i < 20; ++i) drop(pile[0].blocks[--pile[0].count]);
    while (!stop) {
        for (int i = 0; i < 16; ++i) p[i] = take(1008);
        for (int i = 0; i < 16; ++i) drop(p[i]);
        InterlockedIncrement(&turns);
    }
}

static void wait_for_batch(void) {
    start_actors(2);
    void *first = take(1008), *p = NULL;
    gift = first;
    on(1, release_gift, NULL);
    refuse_pages = 1;
    wanted = 1008;
    on(1, take_wanted, &p);
    REQUIRE(p == first);                                     // the cache of actor 1 is empty again
    pile_size = 1008;
    on(0, take_all, (void *)0);
    begin(0, move_batches, NULL);
    while (turns < 50) YieldProcessor();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    for (LONGLONG i = now.QuadPart % 400; i > 0; --i) YieldProcessor();
    on(1, take_wanted, &p);
    stop = 1;
    finish(0);
    REQUIRE(p);
}

// One of two free medium blocks in a's shard is always free, while a takes and returns the other. b must find it after the layer fails.
static void move_medium(void *unused) {
    (void)unused;
    while (!stop) {
        drop(take(100000));
        InterlockedIncrement(&turns);
    }
}

static void wait_for_medium(void) {
    int a, b;
    different_shards(&a, &b);
    void *two[2], *p;
    wanted = 100000;
    for (int i = 0; i < 2; ++i) on(a, take_wanted, &two[i]);
    REQUIRE(two[0] && two[1]);
    refuse_pages = 1;
    pile_size = 100000;
    on(b, take_all, (void *)0);                              // all others
    for (int i = 0; i < 2; ++i) on(a, drop_one, two[i]);
    begin(a, move_medium, NULL);
    while (turns < 50) YieldProcessor();
    for (int i = 0; i < 1000; ++i) {
        on(b, take_wanted, &p);
        REQUIRE(p);
        on(b, drop_one, p);
    }
    stop = 1;
    finish(a);
}

// Threads exchange blocks of many sizes and check every byte. All of them start on an empty heap.
enum { Slots = 4096 };
static void *volatile slots[Slots];
static int stress_rounds;
static void exchange(void *argument) {
    uint32_t state = (uint32_t)(uintptr_t)argument * 7919 + 1;
    for (int i = 0; i < stress_rounds; ++i) {
        uint32_t kind = next_random(&state) % 100;
        uint32_t size = 8 + next_random(&state) % (kind < 90 ? 1001 : kind < 99 ? 9000 : 400000);
        void *mine = take_marked(size, next_random(&state));
        void *old = InterlockedExchangePointer((void *volatile *)&slots[next_random(&state) % Slots], mine);
        if (old) drop_marked(old);
    }
}

static void stress(int threads, int rounds) {
    stress_rounds = rounds;
    start_actors(threads);
    for (int i = 0; i < threads; ++i) begin(i, exchange, (void *)(uintptr_t)i);
    for (int i = 0; i < threads; ++i) finish(i);
    for (int i = 0; i < Slots; ++i) if (slots[i]) drop_marked(slots[i]);
}

// Section 7 of docs/THREAD_CACHE.md: the pages held in the second half of the repetitions stay near those of the first. Not a unit test.
static void repeat(int times, int threads, int count, int size) {
    short_size = (uint32_t)size;
    uint64_t first = 0, second = 0;
    for (int i = 0; i < times; ++i) {
        sequence(threads, count);
        uint64_t *half = i < times / 2 ? &first : &second;
        if (held > *half) *half = held;
        printf("%llu ", held / MiB);
        fflush(stdout);
    }
    puts("MiB");
    REQUIRE(second <= first + 4 * MiB);
}

int main(int argc, char **argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    if (argc < 2) return 2;
    const char *name = argv[1];
    int a = argc > 2 ? atoi(argv[2]) : 0, b = argc > 3 ? atoi(argv[3]) : 0, c = argc > 4 ? atoi(argv[4]) : 0, d = argc > 5 ? atoi(argv[5]) : 0;
    if (!strcmp(name, "sizes")) sizes();
    else if (!strcmp(name, "batches")) batches();
    else if (!strcmp(name, "slab_limits")) slab_limits();
    else if (!strcmp(name, "mixed_refill")) mixed_refill();
    else if (!strcmp(name, "recycled_pages")) recycled_pages();
    else if (!strcmp(name, "borrow_all")) borrow_all();
    else if (!strcmp(name, "shards")) shards();
    else if (!strcmp(name, "whole_pages")) whole_pages();
    else if (!strcmp(name, "handover")) handover();
    else if (!strcmp(name, "inherited")) inherited();
    else if (!strcmp(name, "record_collisions")) record_collisions();
    else if (!strcmp(name, "other_shards")) other_shards();
    else if (!strcmp(name, "medium_shards")) medium_shards();
    else if (!strcmp(name, "medium_halves")) medium_halves();
    else if (!strcmp(name, "large_runs")) large_runs();
    else if (!strcmp(name, "simultaneous_start")) simultaneous_start();
    else if (!strcmp(name, "flow")) flow((size_t)a, (size_t)b);
    else if (!strcmp(name, "no_pages")) no_pages();
    else if (!strcmp(name, "no_release")) no_release();
    else if (!strcmp(name, "wait_for_pages")) wait_for_pages();
    else if (!strcmp(name, "kept")) kept(a);
    else if (!strcmp(name, "kept_pages")) kept_pages();
    else if (!strcmp(name, "batch_count")) batch_count(a);
    else if (!strcmp(name, "conserved")) conserved(a);
    else if (!strcmp(name, "wait_for_batch")) wait_for_batch();
    else if (!strcmp(name, "wait_for_medium")) wait_for_medium();
    else if (!strcmp(name, "stress")) stress(a, b);
    else if (!strcmp(name, "repeat")) repeat(a, b, c, d);
    else return 2;
    printf("%s: held %llu KiB, peak %llu KiB\n", name, held / 1024, held_peak / 1024);
    return 0;
}
