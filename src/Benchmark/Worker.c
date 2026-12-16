// One workload per process. All timed calls go directly to the same DLL as the tests.
// The workloads and their names are described in README.md. No workload allocates before it is meant to: the first Region is part of it.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../KimiAlloc/Native/KimiAlloc.h"


static void *take(size_t size) {
    void *p = kimi_alloc(size);
    if (!p || ((uintptr_t)p & 15)) abort();
    return p;
}

static void drop(void *p) {
    if (kimi_free(p) != -1) abort();
}

// Write into each live node so this measures populated storage too.
struct node { struct node *prev, *next; uint64_t value; };
_Static_assert(sizeof(struct node) == 24, "requires x64");

static size_t nodes(size_t count, size_t bytes) {
    struct node *head = NULL, *tail = NULL;
    for (size_t i = 0; i < count; ++i) {
        struct node *n = take(bytes);
        *n = (struct node){tail, NULL, i};
        if (tail) tail->next = n;
        else head = n;
        tail = n;
    }
    for (size_t i = 0; i < count; ++i) {
        if (!head || head->value != i) abort();
        struct node *next = head->next;
        drop(head);
        head = next;
    }
    if (head) abort();
    return count;
}

static size_t list(void) { return nodes(1000000, 24); }
static size_t change_class(void) {
    size_t first = nodes(1000000, 24);
    return first + nodes(500000, 56);
}

static size_t reuse(void) {
    for (size_t i = 0; i < 2000000; ++i) {
        void *p = take(24);
        *(volatile unsigned char *)p = (unsigned char)i;
        drop(p);
    }
    return 2000000;
}

static size_t mixed(void) {
    void *slots[64] = {0};
    uint32_t state = 12345;
    for (size_t i = 0; i < 1000000; ++i) {
        state = state * 1664525u + 1013904223u;
        const size_t size = 1 + state % 300;
        unsigned char *p = take(size);
        p[0] = p[size - 1] = (unsigned char)i;
        if (slots[i % 64]) drop(slots[i % 64]);
        slots[i % 64] = p;
    }
    for (size_t i = 0; i < 64; ++i) drop(slots[i]);
    return 1000000;
}

static size_t growth(void) {
    size_t pairs = 0;
    for (int i = 0; i < 20000; ++i) {
        void *old = NULL;
        for (size_t bytes = 32; bytes <= 131072; bytes *= 2) {
            unsigned char *p = take(bytes);
            p[0] = p[bytes - 1] = (unsigned char)i;
            if (old) drop(old);
            old = p;
            ++pairs;
        }
        drop(old);
    }
    return pairs;
}

static size_t runs(size_t even, size_t odd, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        size_t bytes = i % 2 ? odd : even;
        unsigned char *p = take(bytes);
        p[0] = p[bytes - 1] = (unsigned char)i;
        drop(p);
    }
    return count;
}

static size_t same_run(void) { return runs(307200, 307200, 100000); }
static size_t alternate(void) { return runs(307200, 614400, 5000); }

// ---- Parallel workloads: T threads do the same number of pairs each, and the time of one thread's pair is reported.

enum { MaxThreads = 8, Pool = 64, RingSlots = 1024, ChurnBlocks = 100000 };

typedef struct parallel parallel_case;
struct parallel {
    const char *name;
    void (*body)(const parallel_case *, int);
    size_t ops;                          // pairs per thread
    size_t size;                         // block size, or the largest size of mixed
    size_t batch;                        // blocks held at once by burst
    size_t hold;                         // blocks of that size each thread keeps from before the timing (H)
    int long_lived, vacated;             // the main thread keeps 2 MiB of 24-byte blocks (L), or 1 in 64 of 64 MiB (M)
    int pool;                            // the threads are 8 random ones of 64 live threads
};

static int parallel_threads;
static uint32_t next_random(uint32_t *state) {
    *state = *state * 1664525u + 1013904223u;
    return *state >> 7;
}

static void touch(void *p) { *(volatile unsigned char *)p = 1; }

static void p_reuse(const parallel_case *c, int id) {
    (void)id;
    for (size_t i = 0; i < c->ops; ++i) {
        void *p = take(c->size);
        touch(p);
        drop(p);
    }
}

// Two classes whose live count goes between 0 and 1: one pass is two pairs, reported as one.
static void p_nest(const parallel_case *c, int id) {
    (void)id;
    for (size_t i = 0; i < c->ops; ++i) {
        void *outer = take(24), *inner;
        touch(outer);
        inner = take(56);
        touch(inner);
        drop(inner);
        drop(outer);
    }
}

static void p_mixed(const parallel_case *c, int id) {
    void *slots[64] = {0};
    uint32_t state = 12345u + (uint32_t)id;
    for (size_t i = 0; i < c->ops; ++i) {
        size_t size = 1 + next_random(&state) % c->size;
        unsigned char *p = take(size);
        p[0] = p[size - 1] = 1;
        if (slots[i % 64]) drop(slots[i % 64]);
        slots[i % 64] = p;
    }
    for (size_t i = 0; i < 64; ++i) if (slots[i]) drop(slots[i]);
}

static void p_burst(const parallel_case *c, int id) {
    (void)id;
    void **blocks = malloc(c->batch * sizeof(void *));
    if (!blocks) abort();
    for (size_t i = 0; i < c->ops; i += c->batch) {
        for (size_t j = 0; j < c->batch; ++j) touch(blocks[j] = take(c->size));
        for (size_t j = 0; j < c->batch; ++j) drop(blocks[j]);
    }
    free(blocks);
}

static void p_churn(const parallel_case *c, int id) {
    void **blocks = malloc(ChurnBlocks * sizeof(void *));
    if (!blocks) abort();
    for (size_t i = 0; i < ChurnBlocks; ++i) blocks[i] = take(c->size);
    uint32_t state = (uint32_t)id + 9;
    for (size_t i = 0; i < c->ops; ++i) {
        void **slot = &blocks[next_random(&state) % ChurnBlocks];
        drop(*slot);
        touch(*slot = take(c->size));
    }
    for (size_t i = 0; i < ChurnBlocks; ++i) drop(blocks[i]);
    free(blocks);
}

// Threads 2k and 2k + 1 are a pair: the first allocates, the second releases.
static struct { _Alignas(64) void *volatile slot[RingSlots]; } rings[MaxThreads / 2];
static void p_handover(const parallel_case *c, int id) {
    void *volatile *ring = rings[id / 2].slot;
    if (parallel_threads == 1) {         // one thread in both parts: it fills the ring, then empties it
        for (size_t i = 0; i < c->ops; i += RingSlots) {
            for (size_t j = 0; j < RingSlots; ++j) touch(ring[j] = take(c->size));
            for (size_t j = 0; j < RingSlots; ++j) drop(ring[j]);
        }
        return;
    }
    for (size_t i = 0; i < c->ops; ++i) {
        void *volatile *slot = &ring[i % RingSlots];
        if (id % 2 == 0) {
            while (*slot) YieldProcessor();
            void *p = take(c->size);
            touch(p);
            *slot = p;
        } else {
            void *p;
            while (!(p = *slot)) YieldProcessor();
            *slot = NULL;
            drop(p);
        }
    }
}

// The main thread allocated every block; the threads release equal shares.
static void **shared_blocks;
static void p_fan(const parallel_case *c, int id) {
    for (size_t i = 0; i < c->ops; ++i) drop(shared_blocks[(size_t)id * c->ops + i]);
}

static const parallel_case parallel_cases[] = {
    {"reuse", p_reuse, 1000000, .size = 24}, {"reuseL", p_reuse, 1000000, .size = 24, .long_lived = 1},
    {"reuse2000", p_reuse, 500000, .size = 2000}, {"nestL", p_nest, 500000, .long_lived = 1},
    {"mixed300", p_mixed, 500000, .size = 300}, {"mixed1008", p_mixed, 400000, .size = 1008},
    {"mixed1008L", p_mixed, 400000, .size = 1008, .long_lived = 1}, {"mixed4000", p_mixed, 400000, .size = 4000},
    {"burst64x300", p_burst, 600000, .size = 64, .batch = 300}, {"burst64x20000", p_burst, 600000, .size = 64, .batch = 20000},
    {"burst1000x100", p_burst, 200000, .size = 1000, .batch = 100}, {"burst1000x4000", p_burst, 200000, .size = 1000, .batch = 4000},
    {"burst1000x100H", p_burst, 200000, .size = 1000, .batch = 100, .hold = 1100},
    {"burst1000x100HM", p_burst, 200000, .size = 1000, .batch = 100, .hold = 1100, .vacated = 1},
    {"burst64x300HM", p_burst, 400000, .size = 64, .batch = 300, .hold = 20000, .vacated = 1},
    {"churn", p_churn, 800000, .size = 24}, {"reusePool", p_reuse, 1000000, .size = 24, .pool = 1},
    {"nestLPool", p_nest, 500000, .long_lived = 1, .pool = 1}, {"mixed1008Pool", p_mixed, 400000, .size = 1008, .pool = 1},
    {"pc64", p_handover, 400 * RingSlots, .size = 64}, {"pc1000", p_handover, 400 * RingSlots, .size = 1000},
    {"fan24", p_fan, 300001, .size = 24}, {"fan64", p_fan, 200001, .size = 64}, {"fan1000", p_fan, 20001, .size = 1000},
    {"reuse300000", p_reuse, 200000, .size = 300000}, {"burst1000x10000", p_burst, 200000, .size = 1000, .batch = 10000}
};

static const parallel_case *current;
static HANDLE pool_end;
static volatile LONG waiting, started;

static DWORD WINAPI parallel_thread(void *id) {
    for (size_t i = 0; i < current->hold; ++i) touch(take(current->size));
    InterlockedIncrement(&waiting);
    while (!started) YieldProcessor();
    current->body(current, (int)(intptr_t)id);
    return 0;
}

static DWORD WINAPI idle_thread(void *unused) {
    (void)unused;
    return WaitForSingleObject(pool_end, INFINITE);
}

static HANDLE start_thread(LPTHREAD_START_ROUTINE body, void *argument) {
    HANDLE thread = CreateThread(NULL, 0, body, argument, 0, NULL);
    if (!thread) abort();
    return thread;
}

static LONGLONG ticks(void) {
    LARGE_INTEGER now;
    if (!QueryPerformanceCounter(&now)) abort();
    return now.QuadPart;
}

static size_t run_parallel(const parallel_case *c, int threads, LONGLONG *elapsed) {
    current = c;
    parallel_threads = threads;
    if (c->vacated) {
        enum { Count = 64 * 1048 };
        void **blocks = malloc(Count * sizeof(void *));
        if (!blocks) abort();
        for (size_t i = 0; i < Count; ++i) blocks[i] = take(1000);
        for (size_t i = 0; i < Count; ++i) if (i % 64) drop(blocks[i]);
        free(blocks);
    }
    if (c->long_lived) for (size_t i = 0; i < (2 << 20) / 24; ++i) touch(take(24));
    if (c->body == p_fan) {
        size_t count = (size_t)threads * c->ops;
        shared_blocks = malloc(count * sizeof(void *));
        if (!shared_blocks) abort();
        for (size_t i = 0; i < count; ++i) touch(shared_blocks[i] = take(c->size));
    }

    // With a pool, the working threads take random places among the threads created.
    int worker[Pool], slots = c->pool ? Pool : threads;
    for (int i = 0; i < slots; ++i) worker[i] = c->pool ? -1 : i;
    if (c->pool) {
        uint32_t state = (uint32_t)ticks();
        for (int i = 0; i < threads; ) {
            int place = (int)(next_random(&state) % Pool);
            if (worker[place] < 0) worker[place] = i++;
        }
        if (!(pool_end = CreateEventW(NULL, TRUE, FALSE, NULL))) abort();
    }
    HANDLE working[MaxThreads], idle[Pool];
    int idle_count = 0;
    for (int i = 0; i < slots; ++i) {
        if (worker[i] < 0) idle[idle_count++] = start_thread(idle_thread, NULL);
        else working[worker[i]] = start_thread(parallel_thread, (void *)(intptr_t)worker[i]);
    }
    while (waiting < threads) Sleep(0);
    LONGLONG start = ticks();
    started = 1;
    if (WaitForMultipleObjects((DWORD)threads, working, TRUE, INFINITE) != WAIT_OBJECT_0) abort();
    *elapsed = ticks() - start;
    if (c->pool) {
        SetEvent(pool_end);
        if (WaitForMultipleObjects((DWORD)idle_count, idle, TRUE, INFINITE) != WAIT_OBJECT_0) abort();
    }
    return c->ops;
}

// ---- Retention after threads end: the result is the retained memory. The time is not compared.

typedef struct {
    const char *name;
    size_t (*run)(int, int, int);
    int threads, at_once;
    int blocks;
    size_t size;                         // 0: random sizes from 1 to 1,000 bytes
} retention_case;

static int short_blocks;
static size_t short_size;

static DWORD WINAPI short_random(void *seed) {
    uint32_t state = (uint32_t)(uintptr_t)seed * 7919 + 1;
    void **blocks = VirtualAlloc(NULL, short_blocks * sizeof(void *), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!blocks) abort();
    for (int i = 0; i < short_blocks; ++i) touch(blocks[i] = take(short_size ? short_size : 1 + next_random(&state) % 1000));
    for (int i = short_blocks - 1; i > 0; --i) {
        state = state * 1664525u + 1013904223u;
        int j = (int)(((uint64_t)state * (uint64_t)(i + 1)) >> 32);
        void *other = blocks[i];
        blocks[i] = blocks[j];
        blocks[j] = other;
    }
    for (int i = 0; i < short_blocks; ++i) drop(blocks[i]);
    if (!VirtualFree(blocks, 0, MEM_RELEASE)) abort();
    return 0;
}

static DWORD WINAPI short_all(void *unused) {
    (void)unused;
    void **blocks = VirtualAlloc(NULL, short_blocks * sizeof(void *), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!blocks) abort();
    for (int i = 0; i < short_blocks; ++i) touch(blocks[i] = take(short_size));
    for (int i = 0; i < short_blocks; ++i) drop(blocks[i]);
    if (!VirtualFree(blocks, 0, MEM_RELEASE)) abort();
    return 0;
}

// Keeps 32 blocks, spread over the sequence, which nobody releases.
static DWORD WINAPI short_survivors(void *unused) {
    (void)unused;
    void **blocks = VirtualAlloc(NULL, short_blocks * sizeof(void *), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!blocks) abort();
    for (int i = 0; i < short_blocks; ++i) touch(blocks[i] = take(short_size));
    for (int i = 0; i < short_blocks; ++i) if (i % (short_blocks / 31)) drop(blocks[i]);
    if (!VirtualFree(blocks, 0, MEM_RELEASE)) abort();
    return 0;
}

static size_t sequence(LPTHREAD_START_ROUTINE body, int threads, int at_once) {
    for (int i = 0; i < threads; i += at_once) {
        HANDLE group[MaxThreads];
        for (int j = 0; j < at_once; ++j) group[j] = start_thread(body, (void *)(uintptr_t)(i + j));
        if (WaitForMultipleObjects((DWORD)at_once, group, TRUE, INFINITE) != WAIT_OBJECT_0) abort();
        for (int j = 0; j < at_once; ++j) CloseHandle(group[j]);
    }
    return (size_t)threads * (size_t)short_blocks;
}

static size_t r_random(int threads, int at_once, int unused) { (void)unused; return sequence(short_random, threads, at_once); }
static size_t r_all(int threads, int at_once, int unused) { (void)unused; return sequence(short_all, threads, at_once); }
static size_t r_survivors(int threads, int at_once, int unused) { (void)unused; return sequence(short_survivors, threads, at_once); }

static DWORD WINAPI short_one(void *size) {
    drop(take((size_t)size));
    return 0;
}

// About 1 MiB of long-lived blocks, then a thread that uses one block, again and again; at the end everything is released.
static size_t r_pin(int rounds, int at_once, int per_round) {
    (void)at_once;
    static const uint16_t sizes[] = {16, 32, 48, 64, 80, 96, 112, 128, 144, 160, 192, 224, 256, 288, 336, 400, 448, 496, 576, 672, 800, 1008};
    size_t count = (size_t)rounds * (size_t)per_round;
    void **blocks = VirtualAlloc(NULL, count * sizeof(void *), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!blocks) abort();
    for (int r = 0; r < rounds; ++r) {
        for (int i = 0; i < per_round; ++i) blocks[r * per_round + i] = take(short_size);
        HANDLE thread = start_thread(short_one, (void *)(uintptr_t)sizes[r / 254 % 22]);
        WaitForSingleObject(thread, INFINITE);
        CloseHandle(thread);
    }
    for (size_t i = 0; i < count; ++i) drop(blocks[i]);
    if (!VirtualFree(blocks, 0, MEM_RELEASE)) abort();
    return count;
}

static const retention_case retention_cases[] = {
    {"threads", r_random, 2000, 1, 200, 0}, {"threads20k", r_random, 2000, 1, 20000, 0}, {"threads20kx8", r_random, 2000, 8, 20000, 0},
    {"scatter", r_random, 1, 1, 1000000, 24}, {"pin254", r_pin, 254, 1, 1020, 1000}, {"pin1000", r_pin, 1000, 1, 1020, 1000},
    {"survivors64", r_survivors, 128, 1, 500000, 64}, {"survivors1000", r_survivors, 128, 1, 40000, 1000},
    {"medium2000", r_all, 300, 1, 5000, 2000}, {"medium100000", r_all, 300, 1, 100, 100000}
};

static const struct { const char *name; size_t (*run)(void); } cases[] = {
    {"reuse24", reuse}, {"list24", list}, {"change24to56", change_class},
    {"mixed1to300", mixed}, {"growth", growth}, {"run300k", same_run},
    {"alternate300k600k", alternate}
};

static PROCESS_MEMORY_COUNTERS_EX memory(void) {
    PROCESS_MEMORY_COUNTERS_EX info = {0};
    if (!GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&info, sizeof(info)))
        abort();
    return info;
}

// One logical processor of each core of the fastest kind, so that threads share no core and cores do not differ.
static DWORD_PTR fast_cores(void) {
    static _Alignas(8) unsigned char buffer[65536];
    DWORD bytes = sizeof(buffer);
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore, (void *)buffer, &bytes)) abort();
    DWORD_PTR mask = 0;
    int fastest = -1;
    for (DWORD at = 0; at < bytes; ) {
        SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *core = (void *)(buffer + at);
        DWORD_PTR first = core->Processor.GroupMask[0].Mask;
        first &= ~first + 1;
        if (core->Processor.EfficiencyClass > fastest) {
            fastest = core->Processor.EfficiencyClass;
            mask = 0;
        }
        if (core->Processor.EfficiencyClass == fastest && core->Processor.GroupMask[0].Group == 0) mask |= first;
        at += core->Size;
    }
    return mask;
}

static void restrict_to(DWORD_PTR mask) {
    if (!SetProcessAffinityMask(GetCurrentProcess(), mask)) abort();
}

static int report(size_t pairs, LONGLONG elapsed, PROCESS_MEMORY_COUNTERS_EX before) {
    LARGE_INTEGER frequency;
    if (!QueryPerformanceFrequency(&frequency)) return 1;
    PROCESS_MEMORY_COUNTERS_EX after = memory();
    printf("%zu,%.6f,%lld,%lld,%lld\n", pairs, (double)elapsed * 1e9 / (double)frequency.QuadPart / (double)pairs,
           (long long)after.PeakPagefileUsage, (long long)after.PrivateUsage - (long long)before.PrivateUsage,
           (long long)before.PrivateUsage);
    return 0;
}

// --list prints each workload, and "parallel" after the ones that call the allocator from several threads at once.
static void print_names(void) {
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) puts(cases[i].name);
    for (size_t i = 0; i < sizeof(parallel_cases) / sizeof(parallel_cases[0]); ++i) {
        const parallel_case *c = &parallel_cases[i];
        if (!c->pool) printf("%s@1\n", c->name);
        if (c->body == p_handover) printf("%s@2 parallel\n", c->name);
        printf("%s@8 parallel\n", c->name);
    }
    for (size_t i = 0; i < sizeof(retention_cases) / sizeof(retention_cases[0]); ++i)
        printf("%s%s\n", retention_cases[i].name, retention_cases[i].at_once > 1 ? " parallel" : "");
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (!strcmp(argv[1], "--list")) {
        print_names();
        return 0;
    }
    PROCESS_MEMORY_COUNTERS_EX before = memory();
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        if (strcmp(argv[1], cases[i].name)) continue;
        DWORD_PTR cores = fast_cores();
        restrict_to(cores & (~cores + 1));
        LONGLONG start = ticks();
        size_t pairs = cases[i].run();
        return report(pairs, ticks() - start, before);
    }
    for (size_t i = 0; i < sizeof(parallel_cases) / sizeof(parallel_cases[0]); ++i) {
        size_t length = strlen(parallel_cases[i].name);
        if (strncmp(argv[1], parallel_cases[i].name, length) || argv[1][length] != '@') continue;
        int threads = atoi(argv[1] + length + 1);
        if (threads < 1 || threads > MaxThreads) return 2;
        restrict_to(fast_cores());
        LONGLONG elapsed;
        size_t pairs = run_parallel(&parallel_cases[i], threads, &elapsed);
        return report(pairs, elapsed, before);
    }
    for (size_t i = 0; i < sizeof(retention_cases) / sizeof(retention_cases[0]); ++i) {
        const retention_case *c = &retention_cases[i];
        if (strcmp(argv[1], c->name)) continue;
        short_blocks = c->blocks;
        short_size = c->size;
        LONGLONG start = ticks();
        size_t pairs = c->run(c->threads, c->at_once, c->blocks);
        return report(pairs, ticks() - start, before);
    }
    return 2;
}
