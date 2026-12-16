// One workload per process. All timed calls go directly to the same DLL as the tests.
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

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        if (!strcmp(argv[1], "--list")) {
            puts(cases[i].name);
            continue;
        }
        if (strcmp(argv[1], cases[i].name)) continue;
        LARGE_INTEGER start, end, freq;
        if (!QueryPerformanceFrequency(&freq)) return 1;
        PROCESS_MEMORY_COUNTERS_EX before = memory();
        if (!QueryPerformanceCounter(&start)) return 1;
        size_t pairs = cases[i].run();
        if (!QueryPerformanceCounter(&end)) return 1;
        PROCESS_MEMORY_COUNTERS_EX after = memory();
        printf("%zu,%.6f,%lld,%lld,%lld\n", pairs,
               (end.QuadPart - start.QuadPart) * 1e9 / freq.QuadPart / pairs,
               (long long)after.PeakPagefileUsage,
               (long long)after.PrivateUsage - (long long)before.PrivateUsage,
               (long long)before.PrivateUsage);
        return 0;
    }
    return strcmp(argv[1], "--list") ? 2 : 0;
}
