# KimiAlloc

KimiAlloc is a standalone Windows x64 development solution for the allocator used by
Kimigayo programs. The .NET tests and the native benchmark worker load the same DLL.
There is no dependency on a Kimigayo checkout.

The designs are in Japanese. The thread cache has five implementations, `ThreadCache`, `ThreadCacheA`, `ThreadCacheD`, `ThreadCacheDG` and `ThreadCacheA2`.
**`ThreadCacheDG` is adopted** (2026-12-17). Kimigayo does not use it yet, so `Baseline` stays the default and the reference here.

| Design | Threads | Idea |
| --- | --- | --- |
| [Slab A](docs/SLAB_ALLOCATOR.md), [Slab B](docs/SLAB_ALLOCATOR_B.md) | Single | Page layout and reclamation |
| [Boundary bitmaps](docs/BOUNDARY_BITMAPS.md) | Multiple | Track live starts and ends to merge adjacent holes across sizes |
| [Sharded lists](docs/SHARDED_LISTS.md) | Multiple | Free lists whose head is also the lock |
| [Page ownership](docs/PAGE_OWNERSHIP.md) | Multiple | A thread owns only the pages it is filling |
| [Thread cache](docs/THREAD_CACHE.md), [revision A](docs/THREAD_CACHE_A.md), [revision D](docs/THREAD_CACHE_D.md), [revision DG](docs/THREAD_CACHE_DG.md), [revision A2](docs/THREAD_CACHE_A2.md) | Multiple | **Implemented.** Per-thread lists over 16 shards. Revision A links new slots outside the lock and remembers the last donor shard. Revision D adds up to four whole batches kept in each shard and class. Revision DG keeps the threads' records 4 KiB apart. A2 shortens DG's lookup of the current thread's record. |
| [Sharded slabs](docs/SHARDED_SLAB.md) | Multiple | On hold. Slabs in 16 shards, with a lock for each class and for the pages of a shard |

The last four share [a common design](docs/MT_COMMON.md), which also holds their prototype measurements.
Their C prototypes are in [src/Prototypes](src/Prototypes), to show how each algorithm works. No build uses them.

## Build and test

Use an x64 Windows shell with .NET 10 SDK or later, the .NET 10 runtime, PowerShell 7,
Clang and LLD on PATH, the MSVC x64 build tools and the Windows SDK.
The baseline was built with .NET SDK 11.0.100 and LLVM 22.1.8.

```powershell
dotnet build KimiAlloc.slnx -c Release
dotnet test --solution KimiAlloc.slnx -c Release --no-build
dotnet run --project src/Benchmark -c Release --no-build -- 5
```

The build produces `KimiAlloc.Native.dll` and its import library in
`src/KimiAlloc/bin/<allocator>/Release/net10.0`. The native code uses O2 in both configurations.

The allocator is chosen at build time and is `Baseline` by default. Add `-p:Allocator=<Name>` to
the build and test commands for `Native/Candidates/<Name>.ll.in`. Each allocator has its own output,
so that several can be built and then measured together.

After changing the toolchain, rebuild with `dotnet build -t:Rebuild -c Release`.

## Interface

With `Baseline`, serialize calls across the entire process: it has shared mutable state and no locks.
The thread cache candidates may be called from several threads at once, and a block may be released on any thread.
Each live pointer must be returned exactly once to the DLL that allocated it. Memory is
uninitialized. Invalid frees and access after release are undefined.

```csharp
using KimiAlloc;

unsafe
{
    void* p = Heap.Alloc(24);
    if (p == null) throw new OutOfMemoryException();
    try
    {
        new Span<byte>(p, 24).Clear();
    }
    finally
    {
        Heap.Free(p);
    }
}
```

| .NET | Native C | Contract |
| --- | --- | --- |
| `Heap.Alloc(nuint)` | `kimi_alloc(size_t)` | 16-byte aligned storage, or null on failure or a request above INT64_MAX. Zero takes the minimum block. |
| `Heap.Free(void*)` | `kimi_free(void*)` | Null is a no-op. Native returns -1 on success or the Windows error code. The managed call throws Win32Exception for an OS failure. |

The zero-size policy matches the internal heap. Kimigayo's higher-level Raw.allocate
handles zero separately without calling the heap. C or C++ consumers include
[the header](src/KimiAlloc/Native/KimiAlloc.h) and link KimiAlloc.Native.lib.

## Source and tests

[HeapRuntime.ll.in](src/KimiAlloc/Native/HeapRuntime.ll.in) was copied byte-for-byte from
`src/Kimi/Compiler/Backend/HeapRuntime.ll.in` at
[Kimigayo 00d84dbc](https://github.com/archi-Doc/Kimigayo/tree/00d84dbcbd94ebd2b57f88a29ec97f043590e96d)
under the [MIT license](LICENSE). The original SHA-256 is
`08B99E3796B58B37431923EC8311C9373D7D4141B135E991A1C77B9BE4431789`.
It is the baseline that candidate allocators are measured against, so do not edit it;
[AGENTS.md](AGENTS.md#files) states where candidates go. Native/Build.ps1 binds
the internal signatures and combines the template with Windows.ll (the two
page functions from WindowsPlatform.ll.in, and the thread identity added here for
multithreaded candidates) and Api.ll (the public ABI) in obj/.

The baseline uses 14 power-of-two classes, a 16-byte header and 1 MiB regions.
Small blocks stay in per-class free lists after release. Above 256 KiB including
the header, one page run up to 1 MiB can be cached. A process exit releases the heap.

[HeapTests](tests/KimiAlloc.Tests/HeapTests.cs) covers alignment, non-overlap,
boundary sizes, input guards and mixed lifetimes. [BaselineTests](tests/KimiAlloc.Tests/BaselineTests.cs) separately pins
the current class boundaries, LIFO reuse and large-run cache behavior.

For a candidate, [CandidateTests](tests/KimiAlloc.Tests/CandidateTests.cs) replaces BaselineTests. It runs
[Checks.c](tests/KimiAlloc.Tests/Checks.c), which links the same IR with a page layer that counts pages, fills them with
garbage and fails on request. Stress checks use up to 32 threads. The record lookup check keeps
257 threads alive so that at least two share a bucket. Each check runs in a new process.

## Measurement

The optional arguments are the number of rounds (default 5), the allocators (default `Baseline`)
and the workloads (default all), the last two separated by commas:

```powershell
dotnet run --project src/Benchmark -c Release --no-build -- 11 Baseline,Baseline,ThreadCache reuse24,list24
```

Build each allocator first. Naming one twice shows the noise. Each workload runs in a
new process. The order of workloads and allocators rotates between rounds. The worker measures the native loop
with QueryPerformanceCounter and checks the results. Process startup, memory sampling
and CSV output are outside the timer. Timing includes DLL calls and the work listed below.

| Workload | Allocation and release pairs per process |
| --- | --- |
| reuse24 | 2,000,000 immediate pairs of 24 bytes |
| list24 | Build and drain a doubly linked list of 1,000,000 nodes, checking FIFO order |
| change24to56 | list24 followed by 500,000 nodes of 56 bytes in the same process |
| mixed1to300 | 1,000,000 deterministic sizes in a 64-slot ring |
| growth | 20,000 sequences doubling from 32 bytes to 128 KiB, acquiring the new block before releasing the old one, without copying |
| run300k | 100,000 immediate pairs of 300 KiB |
| alternate300k600k | 5,000 immediate pairs alternating 300 and 600 KiB |

The workloads for multithreaded allocators follow [section 8 of the common design](docs/MT_COMMON.md#8-試作と測定),
where the list is fixed. `Worker.exe --list` prints every name.

- **Parallel.** The suffix `@8` is the number of threads, each on its own performance core. Every thread does
  the same number of pairs, and the time is that of one thread's pair. `L`, `H` and `M` are the conditions of
  section 8, `Pool` means 8 random threads of 64 live ones, `pc` hands blocks from one thread to another, and
  `fan` releases blocks that the main thread allocated.
- **Retention.** `threads`, `scatter`, `pin`, `survivors` and `medium` are read by their retained memory;
  their time includes starting threads.

`Baseline` is not thread-safe, so it skips the workloads that call the allocator from several threads at once.
A timed workload with one thread stays on one performance core.

The console shows medians, and the minimum and maximum time. Each directory under `artifacts/benchmarks/` contains
raw runs and binary hashes. Peak MiB is the absolute process peak commit.
Retained +MiB is the change in private bytes from just before the loop to after
all releases. Both include process overhead. Compare matching workloads on the same
machine and toolchain. These times include native DLL calls and cannot be directly
compared with an inlined allocator in a Kimigayo program.
