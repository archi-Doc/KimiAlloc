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

enum { MaxActors = 32 };
typedef struct { HANDLE thread, go, done; void (*body)(void *); void *argument; } actor;
static actor actors[MaxActors];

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
// pages held stay exactly the same.
static void batches(void) {
    void *blocks[3 * 32 + 1];
    for (int c = 0; c < 22; ++c) {
        uint32_t width = widths[c];
        int n = batch_of((int)width), counts[] = {1, n, n + 1, 2 * n, 2 * n + 1, 3 * n + 1};
        for (int k = 0; k < 6; ++k) {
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
static void mixed_refill(void) {
    int a, b;
    different_shards(&a, &b);
    void *blocks[63], *other[60];
    share first = {blocks, 32, 64}, filler = {other, 60, 64};
    on(a, take_share, &first);
    on(b, take_share, &filler);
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
static void recycled_pages(void) {
    enum { Pages = 255, PerRegion = Pages * 4 };
    void *blocks[2 * PerRegion], *reused[Pages * 5];
    for (int i = 0; i < 2 * PerRegion; ++i) blocks[i] = take_marked(1000, (uint32_t)i);
    char *first = run_of(blocks[0]);
    REQUIRE(run_of(blocks[PerRegion]) != first);
    for (int i = 0; i < PerRegion + 8; ++i) drop_marked(blocks[i]);
    refuse_pages = 1;
    for (int i = 0; i < Pages * 5; ++i) {
        reused[i] = take_marked(800, (uint32_t)i);
        REQUIRE(run_of(reused[i]) == first);
    }
    REQUIRE(kimi_alloc(800) == NULL);
    for (int i = 0; i < Pages * 5; ++i) drop_marked(reused[i]);
    for (int i = PerRegion + 8; i < 2 * PerRegion; ++i) drop_marked(blocks[i]);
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
    for (int round = 0; round < 60; ++round) {
        uint32_t size = sizes_used[round % 6];
        share from_a = {blocks, Each, size}, from_b = {blocks + Each, Each, size};
        begin(a, take_share, &from_a);
        begin(b, take_share, &from_b);
        finish(a);
        finish(b);
        REQUIRE(run_of(blocks[Each / 2]) != run_of(blocks[Each + Each / 2]));
        shuffle(blocks, 2 * Each, (uint32_t)round + 1);
        share part[Workers];
        for (int w = 0; w < Workers; ++w) part[w] = (share){blocks + w * (2 * Each / Workers), 2 * Each / Workers, size};
        for (int w = 0; w < Workers; ++w) begin(w + 4, drop_share, &part[w]);
        for (int w = 0; w < Workers; ++w) finish(w + 4);
        if (round == 29) settled = held_peak;
    }
    REQUIRE(held_peak <= settled + 2 * MiB);
}

// All blocks of each page return together, in three orders, where a page holds no more than a batch; the pages then serve another class.
static void whole_pages(void) {
    static void *blocks[255 * 31];
    for (int c = 7; c < 22; ++c) {
        int width = widths[c], capacity = capacity_of(width), count = 200 * capacity;
        for (int order = 0; order < 3; ++order) {
            for (int i = 0; i < count; ++i) blocks[i] = take_marked((uint32_t)width, (uint32_t)i);
            if (order == 1) for (int i = 0; i < count / 2; ++i) {
                void *other = blocks[i];
                blocks[i] = blocks[count - 1 - i];
                blocks[count - 1 - i] = other;
            }
            if (order == 2) shuffle(blocks, count, (uint32_t)c);
            for (int i = 0; i < count; ++i) drop_marked(blocks[i]);
        }
    }
    // One class at a time used 200 pages. Besides them at most two batches of each class, 430 blocks, can hold a page: 3 Regions and a
    // page run of records. Had the pages not become free for other classes, 15 classes would hold 12 Regions.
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

static void flow(size_t size, size_t pairs) {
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
    for (int i = 0; i < 100; ++i) drop(blocks[i]);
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
    HANDLE thread = CreateThread(NULL, 0, (LPTHREAD_START_ROUTINE)(void *)drop_without_record, loose, 0, NULL);
    REQUIRE(thread);
    WaitForSingleObject(thread, INFINITE);
    on(b, take_until_null, NULL);                             // b reaches the pages of a's shard
    refuse_pages = 0;
    on(b, take_share, &many);
    on(b, drop_share, &many);
}

// The layer fails to release a run: that release reports the error once, and everything else goes on.
static void no_release(void) {
    enum { Count = 20 * 255 * 4 };
    static void *blocks[Count];
    share all = {blocks, Count, 1000};
    take_share(&all);
    refuse_release = 1;
    int errors = 0;
    for (int i = 0; i < Count; ++i) {
        int64_t error = kimi_free(blocks[i]);
        REQUIRE(error == -1 || error == PagesError);
        errors += error == PagesError;
    }
    REQUIRE(refused_releases > 0 && errors > 0 && errors <= refused_releases);
    void *large = take(2 * MiB);
    REQUIRE(kimi_free(large) == PagesError);
    refuse_release = 0;
    take_share(&all);
    drop_share(&all);
}

// The layer has no pages while a's shard always has free ones, in a Region that goes between empty and used. b must find them.
static volatile LONG turns, stop;
static void *volatile gift;
static void keep_region_moving(void *unused) {
    (void)unused;
    static void *mine[255 * 4 + 40];
    void *p[24];
    int n = 0;
    for (int i = 0; i < 255 * 4 + 40; ++i) mine[n++] = take(1000);
    for (int i = 0; i < 48; ++i) drop(mine[--n]);
    gift = mine[--n];
    while (!stop) {
        for (int i = 0; i < 24; ++i) p[i] = take(1000);
        for (int i = 24; i-- > 8;) drop(p[i]);
        for (int i = 0; i < 8; ++i) drop(p[i]);
        InterlockedIncrement(&turns);
    }
}

static void take_small(void *argument) { *(void **)argument = kimi_alloc(64); }
static void release_gift(void *unused) {
    (void)unused;
    drop(gift);                                              // makes a record
}

static DWORD WINAPI start_mover(void *unused) {
    keep_region_moving(unused);
    return 0;
}

static void wait_for_pages(void) {
    HANDLE mover = CreateThread(NULL, 0, start_mover, NULL, 0, NULL);
    REQUIRE(mover);
    while (turns < 100) YieldProcessor();
    refuse_pages = 1;
    start_actors(1);
    on(0, release_gift, NULL);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    for (LONGLONG i = now.QuadPart % 400; i > 0; --i) YieldProcessor();
    void *p = NULL;
    on(0, take_small, &p);
    LONG seen = turns;
    while (turns < seen + 50) YieldProcessor();
    stop = 1;
    WaitForSingleObject(mover, INFINITE);
    REQUIRE(p);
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
    else if (!strcmp(name, "other_shards")) other_shards();
    else if (!strcmp(name, "medium_shards")) medium_shards();
    else if (!strcmp(name, "simultaneous_start")) simultaneous_start();
    else if (!strcmp(name, "flow")) flow((size_t)a, (size_t)b);
    else if (!strcmp(name, "no_pages")) no_pages();
    else if (!strcmp(name, "no_release")) no_release();
    else if (!strcmp(name, "wait_for_pages")) wait_for_pages();
    else if (!strcmp(name, "stress")) stress(a, b);
    else if (!strcmp(name, "repeat")) repeat(a, b, c, d);
    else return 2;
    printf("%s: held %llu KiB, peak %llu KiB\n", name, held / 1024, held_peak / 1024);
    return 0;
}
