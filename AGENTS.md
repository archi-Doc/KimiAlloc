# Kimigayo Principles — A Programming Language for AI

> Types are everything in programming languages; words are everything in design.
> 
>**Shape ideas with words; let types carry the weight.**

1. **One Concept, One Canonical Form**
   Give each concept and operation one clear, consistent form. Allow alternatives only when they provide a distinct practical benefit.

2. **Local Reasoning**
   Make meaning and legality understandable from local code, explicit context, and published contracts. Keep inference and resolution bounded and predictable.

3. **Explicit Semantics**
   Express ownership, failure, conversion, and dependency semantics in syntax or contracts. Allow omission only when meaning remains locally unambiguous.

4. **Compiler Server Protocol**
   Provide a structured interface for:
   - **Diagnostics:** causes, related locations, and repair candidates with explicit preconditions and guarantees.
   - **AST Inspection and Manipulation:** inspect syntax and semantics, apply edits against identified source snapshots, and produce reviewable source changes.
   - **Verifiable Changes:** associate checks, tests, and measurements with exact source and configuration, reporting outcomes and remaining uncertainty.

# KimiAlloc

KimiAlloc develops the memory allocator of Kimigayo programs outside the Kimigayo repository. Several allocators are designed, implemented and tested here, then measured against the **baseline**, the allocator Kimigayo uses today. The best one is adopted into Kimigayo.

This repository builds and tests without a Kimigayo checkout. It is not a general `malloc` replacement: a feature Kimigayo does not need is out of scope.

## Goals

In priority order. When two goals conflict, the higher one wins, and the design states what the lower one loses.

1. **Multithreading.** Blocks may be allocated and released on different threads. The current contract is single-threaded (calls are serialized), so a single-threaded candidate is allowed as a step, but its design states how it extends to threads and what that costs.
2. **Compact source.**
3. **Fast allocation and release of small blocks.**
4. **Little fragmentation,** including the reuse of memory freed by one size for another.
5. **Little wasted space:** headers, rounding and retained free memory.

## Required contract

Every allocator satisfies all of these; a candidate never trades one for speed.

- **Its interface is allocation and release, nothing else:** the two functions below in the template, `kimi_alloc` and `kimi_free` in the public API. There is no initialization, shutdown, thread start or exit notice, flush, trim, statistics or option. The allocator sets itself up on first use, and tests and measurements add no entry point to it.
- **Threads end without notice.** The design bounds what an exited thread leaves behind and states how it is reused. A design may tell threads apart by `__kimi_thread_id` `i64 ()`, an internal platform function whose guarantees are in [MT_COMMON](docs/MT_COMMON.md#プラットフォームへの要求). Anything else it needs from the platform beyond the page functions is stated in the design and approved by the owner before implementation.
- It implements `__kimi_heap_allocate` `ptr (i64 bytes)` and `__kimi_heap_release` `i64 (ptr block)` with the baseline's meaning: 16-byte aligned, uninitialized storage; null on failure; zero bytes takes the smallest block; release returns -1 or the OS error.
- Pages come only from `__kimi_pages` and `__kimi_release_pages`. The allocator makes no OS call and uses no C runtime. It assumes 4 KiB page alignment only, and returns a run with the base and length it was obtained with.
- It is one LLVM IR template, as Kimigayo's runtime needs. Kimigayo also targets Linux x64 and bare-metal x64, so anything that depends on Windows is stated in the design.
- Invalid pointers, double release and use after release are undefined. Detecting them is not required.

# Files

| Path | Contents |
| --- | --- |
| `src/KimiAlloc/Native/HeapRuntime.ll.in` | The baseline: a byte-for-byte copy of Kimigayo's allocator. Do not edit it. Replace it only by a newer Kimigayo version, in its own commit, recording the source revision and hash in README. |
| `src/KimiAlloc/Native/Candidates/<Name>.ll.in` | One file per candidate allocator. |
| `src/KimiAlloc/Native/Windows.ll`, `Api.ll`, `KimiAlloc.h` | The platform functions (pages and thread identity) and the public native interface, shared by every allocator. |
| `src/KimiAlloc/Native/Build.ps1` | Binds the template's markers and builds the DLL. |
| `src/KimiAlloc/Heap.cs` | The .NET interface to the DLL. |
| `src/Prototypes/` | The C prototype of each design, to be read: `<Name>.c`, with what they share in `Common.h` and `Medium.h`. Not part of any build. |
| `src/Benchmark/` | `Worker.c` holds the native workloads; `Program.cs` runs each in a new process and records the results. |
| `tests/KimiAlloc.Tests/` | `HeapTests` checks the contract for every allocator; `BaselineTests` pins the baseline's own policy; `CandidateTests` runs the native checks of `Checks.c` on a multithreaded candidate. |
| `docs/` | One design document per candidate, with its measured results and verdict. `MT_COMMON.md` holds what the multithreaded candidates share. |
| `README.md` | Build, interface, workloads and commands. |
| `artifacts/` | Measurements and other evidence (Git-ignored). |

The allocator is chosen at build time by the `Allocator` property, so the measured code contains no dispatch between allocators. Each allocator has its own output directory.

# Workflow

1. **Design.** Write `docs/<NAME>.md`: the problem, layout, algorithms, invariants, size classes, worst-case retained memory, extension to threads, expected effects and rejected alternatives. Fix the acceptance criteria before measuring. Read the existing designs first and say what differs.
2. **Review.** Someone who did not write the design reviews it before implementation: correctness of the invariants first, then the goals in order.
3. **Implement** the candidate in its own file, as [From C Prototype to LLVM IR](#from-c-prototype-to-llvm-ir) describes. When the design proves wrong, correct the design first.
4. **Test.** Pass every contract test, then add tests for the candidate's own invariants and boundaries.
5. **Benchmark** against the baseline under [Performance](#performance).
6. **Decide.** Record the results and one verdict in the design document: adopted, rejected or revise, with the reason. Keep the document of a rejected candidate; remove its code once no comparison needs it.
7. **Adopt.** The owner chooses the allocator. Moving it to Kimigayo is a separate change in that repository, under its own AGENTS and workflow, with its own measurements: inlined generated code there differs from DLL calls here. After it lands, it becomes the new baseline here.

Improve one thing at a time, so that each measured effect has one cause.

## From C Prototype to LLVM IR

The optimizer treats hand-written IR and C alike, so equivalent IR runs as fast. Changing an algorithm is slower and riskier in IR, so settle the algorithm in C first.

1. **Explore in C.** Try layouts, algorithms and policies in a C prototype with the same two functions. Save its source in `src/Prototypes/<Name>.c`, formatted and commented so that the owner can follow the algorithm by reading it, and begin it with the design it belongs to and its state. Update it when the settled algorithm changes. Keep the exact measured variants with their results under `artifacts/benchmarks/`. No build uses a prototype.
2. **Write the settled algorithm in IR** from the design document, not by translating the prototype or committing compiler output. Bind constants such as class widths, batch sizes and shard counts from one table at build time; write structures as named types, so that a layout change has one place.
3. **Compare the two.** Run the same tests and workloads on the IR and the prototype, built for the same target CPU, and compare the machine code of the common paths. Explain a difference before accepting the IR.
4. **Optimize in the same order.** Show a change of algorithm or policy in C first, then move it to IR. Tune branches, attributes and instructions directly in IR.

# Implementation Design

The required contract and correctness are constraints. Within them, write code that is **consistent, short and fast**, in that order:

- **Consistent:** each concept has one owner, one representation, one canonical path and one name in the design, code and tests.
- **Short:** the least code that does the job coherently, counting deletions; no speculative mechanisms or options.
- **Fast:** shown by measurement, not by argument.

This order governs how code is written. The [goals](#goals) govern which allocator is chosen.

- **Derive, do not repeat.** Values that follow from the size-class table (capacities, thresholds, lookup tables) are generated from it or checked against it.
- **Fix causes.** Before fixing a defect, check every path that makes the same decision and fix them by one rule. Do not add a special case for one size, caller or workload.
- **No hidden failure.** No catch-all, silent fallback or retry that hides a broken invariant. A failure is reported through the contract.
- **Separate restructuring.** Commit a restructuring with unchanged behavior before the behavior change that needs it.
- **Explain invariants.** Each allocator file begins with its contract: block and page layout, who owns each piece of state, invariants and what it never does. For shared state, name the lock or the atomic ordering that protects it, and why it is sufficient.

# Performance

- Keep the common allocation and release paths short: few branches, loads and stores, with page work out of line. Check the generated O2 code when a hot path changes.
- Measure time, peak memory and retained memory together. Report a gain in one with its cost in the others.
- Compare allocators under the same machine, toolchain, flags, workloads and interface. Interleave their runs, and measure the baseline against itself to learn the noise. A difference within that noise is no result.
- Cover immediate reuse, long lists, mixed sizes and lifetimes, a change of size class, growth and large runs. Multithreaded candidates add parallel independent work, release on another thread, producer and consumer, and thread exit.
- Add a workload because real programs do it, not because a candidate wins it. Change a workload for every allocator at once, and never compare results across the change.
- Keep the raw results of every reported run, failed and unfavorable ones included, under `artifacts/benchmarks/` with the binary hashes and environment. Mark estimates and unmeasured claims as such.
- Never add warm-up, drop a workload or relax a criterion to make a candidate pass.

# Verification and Delivery

| Change | Required verification |
| --- | --- |
| Documentation only | Diff and link review. |
| Allocator, native interface or tests | Release build and all tests, for each affected allocator. |
| Allocator hot path or policy | The above and the benchmark against the baseline. |
| Benchmark | Release build and a run of the affected workloads. |

The commands are in [README](README.md#build-and-test). Do not edit sources during a build, test or measurement.

- Assert each rule once, at the lowest public layer that observes it. Cover class boundaries, the sizes on both sides of them, page and region boundaries, exhaustion and page-release failure.
- A defect fix adds a test that fails before the fix and passes after it. Multithreaded code also needs stress tests; passing them does not replace the argument that the synchronization is correct.
- Never weaken an assertion or expectation to make a check pass.
- Commit each unit after its checks pass, staging only its own paths. Report a failed or skipped check as such. Never force-push.

# Documentation

- Write concise, clear English or concise, clear Japanese; keep one language within a document.
- State each fact in one place and link to it. Update README in the same commit when a command, interface or workload changes.
- Separate what is implemented, measured, estimated and proposed.
- Ask the owner before changing the goals, the required contract or this file's policy. Show what differs with a small example or measurement.
