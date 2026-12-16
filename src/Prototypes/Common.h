// What the C prototypes share: page functions, thread identity, spin lock, size classes and large runs (docs/MT_COMMON.md).
// The prototypes show the algorithms and are evidence for the designs. No build uses them, and the allocator itself is LLVM IR.
#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <intrin.h>
#include <stddef.h>
#include <stdint.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

#define API __declspec(dllexport)
#define NOINLINE __declspec(noinline)
#define CACHE_LINE __declspec(align(64))
#define LIKELY(x) __builtin_expect(!!(x), 1)

enum { PageSize = 4096, RegionSize = 1 << 20, SmallMax = 1008, MediumMax = 262128 };

// The next free block is linked through the first word of a free block.
#define LINK(block) (*(void **)(block))
#define PAGE_OF(block) ((u8 *)((u64)(block) & ~(u64)(PageSize - 1)))

// ---- Platform

static void *pages(u64 bytes) { return VirtualAlloc(NULL, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); }
static int64_t release_pages(void *run, u64 bytes) {
    (void)bytes;
    return VirtualFree(run, 0, MEM_RELEASE) ? -1 : (int64_t)GetLastError();
}
static inline u64 thread_id(void) { return __readgsqword(0x30); } // the address of the TEB

// ---- Atomics and the spin lock

#define EXCHANGE(p, v) __atomic_exchange_n(p, v, __ATOMIC_ACQUIRE)
#define STORE_RELEASE(p, v) __atomic_store_n(p, v, __ATOMIC_RELEASE)
#define LOAD_HINT(p) __atomic_load_n(p, __ATOMIC_RELAXED)
#define LOAD_ACQUIRE(p) __atomic_load_n(p, __ATOMIC_ACQUIRE)
#define CAS(p, expected, v) __atomic_compare_exchange_n(p, expected, v, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)

typedef volatile int Lock;
static inline void lock(Lock *l) {
    while (EXCHANGE(l, 1))
        while (LOAD_HINT(l)) _mm_pause();
}
static inline int try_lock(Lock *l) { return !LOAD_HINT(l) && !EXCHANGE(l, 1); }
static inline void unlock(Lock *l) { STORE_RELEASE(l, 0); }

// A number from 0 to 2^bits - 1 for the calling thread.
static inline u32 hash_id(u64 id, int bits) { return ((u32)(id >> 13) * 0x9E3779B9u) >> (32 - bits); }

// ---- Size classes: 22 small ones in 4 KiB Slabs, 8 medium ones of 2 to 256 KiB

enum { Classes = 22, SlabHeader = 32 };
static const u16 width[Classes] = {16,  32,  48,  64,  80,  96,  112, 128, 144, 160, 192,
                                   224, 256, 288, 336, 400, 448, 496, 576, 672, 800, 1008};
#define CAPACITY(c) ((u32)(PageSize - SlabHeader) / width[c])

// The class of a size, by (size + 15) / 16.
static const u8 class_of[64] = {0,  0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 10, 11, 11, 12, 12, 13, 13, 14, 14, 14,
                                15, 15, 15, 15, 16, 16, 16, 17, 17, 17, 18, 18, 18, 18, 18, 19, 19, 19, 19, 19, 19, 20,
                                20, 20, 20, 20, 20, 20, 20, 21, 21, 21, 21, 21, 21, 21, 21, 21, 21, 21, 21, 21};
static inline int medium_class(u64 bytes) { return 64 - __builtin_clzll(bytes + 15) - 11; }

// The first byte of a block's page tells its kind: 0 large run, 1 to 22 small class + 1, 32 to 39 medium class + 32.
enum { MediumTag = 32 };

// ---- Large runs: one released run of at most 1 MiB is kept. The word that holds it is also its lock.

#define BUSY ((void *)1)
static void *volatile spare_run;

static NOINLINE void *large_alloc(u64 bytes) {
    u64 run = (bytes + 16 + PageSize - 1) & ~(u64)(PageSize - 1);
    u8 *p = NULL;
    if (run <= RegionSize) {
        p = EXCHANGE(&spare_run, BUSY);
        if (p == BUSY) {
            p = NULL; // another thread is using it: take pages from the OS instead of waiting
        } else if (p && *(u64 *)p == run) {
            STORE_RELEASE(&spare_run, (void *)NULL);
        } else {
            STORE_RELEASE(&spare_run, (void *)p);
            p = NULL;
        }
    }
    if (!p && !(p = pages(run))) return NULL;
    *(u64 *)p = run;
    return p + 16;
}

static NOINLINE int64_t large_free(u8 *p) {
    u64 run = *(u64 *)p;
    void *victim = p;
    if (run <= RegionSize) {
        void *old = EXCHANGE(&spare_run, BUSY);
        if (old != BUSY) {
            STORE_RELEASE(&spare_run, (void *)p);
            victim = old;
        }
    }
    return victim ? release_pages(victim, *(u64 *)victim) : -1;
}
