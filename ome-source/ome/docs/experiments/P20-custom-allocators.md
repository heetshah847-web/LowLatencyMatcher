# P20 · Custom allocators for order objects

**Question.** Orders arrive and leave one at a time, in any order. Which way of obtaining order memory fits that lifetime best: global `new`/`delete`, the engine's fixed object pool, a bounded bump arena, or the standard PMR resources? And can an arena's speed hide unbounded growth?

**Answer in one line.** Keep the object pool. It does no allocation in steady state, reuses a cancelled slot on the next add, fails cleanly at capacity, and its cancel+add pair was the fastest at every depth (4–15 ns). Arenas look fast and allocation-free until they run out. With 1,024 live orders a bounded arena sized for 65,536 orders failed after 64,513 cancel+add pairs. An unbounded monotonic resource grew to 170 MB over 2 M pairs. Arenas belong to data that dies together, such as the events of one request.

## What was built

| Piece | File |
|---|---|
| `BoundedArena`: bump allocator over one up-front buffer. `try_allocate` returns nullptr when full, it counts dead bytes and the high-water mark, and `reset()` is the only way to reclaim. It is also a `std::pmr::memory_resource` | [arena.hpp](../../include/ome/memory/arena.hpp) |
| `CountingResource`: pass-through PMR resource that counts upstream calls and live/peak bytes | [counting_resource.hpp](../../include/ome/memory/counting_resource.hpp) |
| One order-store interface (`create`, `destroy`, `stats`, `reserved_bytes`) over six strategies: new/delete, `ObjectPool`, `BoundedArena`, `unsynchronized_pool_resource`, `monotonic_buffer_resource` on a fixed buffer, and a PMR pool drawing from a fixed monotonic buffer | [order_allocators.hpp](../../include/ome/memory/order_allocators.hpp) |
| Arena and counting-resource unit tests | [arena.cpp](../../tests/unit/arena.cpp) |
| Typed tests over all six stores: destructor counts, a seeded create/destroy stream checked against a map model (3 seeds × 20,000 ops, no overlap among live objects), constant-live churn, exhaustion, reuse after cancel, reset | [order_allocators.cpp](../../tests/unit/order_allocators.cpp) |
| `ome_alloc_lab`: steady churn, exhaustion, long churn and request-scoped scratch. Replaces global `operator new` to count every malloc and live heap byte | [alloc_lab.cpp](../../bench/alloc_lab.cpp) |
| Raw output, three runs | [p20_alloc_lab.txt](../../bench/results/p20_alloc_lab.txt) |

The engine is unchanged. It already uses `ObjectPool<Order>`, and this phase found no reason to replace it.

## Experiment record

| Field | Notes |
|---|---|
| Phase, date and commit | P20, 2026-12-23, branch `lane-h-memory`, first commit containing this file |
| Question and prediction | Prediction: the pool would beat new/delete by ~5×; the PMR pool would match the hand-written pool (same idea, standard code); the arena would be fastest of all and fail only at exactly capacity − live churn pairs. The first and last held. The PMR pool was the slowest strategy measured, 5–30× slower than `ObjectPool`. The arena was only fastest before the lab charged it for reading the victim. |
| Baseline and single change | Baseline: `ObjectPool<ome::detail::Order>` (64-byte engine order node). One change per row: the store behind `create`/`destroy`. Every store sees the same seeded victim sequence. |
| Workload, input size and seed | Steady churn: fill 64 / 1,024 / 16,384 / 65,536 live orders, then 65,536 pairs of "read a random victim, destroy it, create a new order". Bounded stores hold 131,072 orders (8 MiB). Exhaustion at the engine default of C = 65,536. Long churn: 1,024 live, 2,000,000 pairs. Scratch: k = 1, 9, 64, 512 events of 48 bytes per request. Seed 42. |
| Hardware, OS, compiler and flags | AMD Ryzen AI 9 HX 375 (24 logical CPUs, 1 MiB L2 per core, 16 MiB L3), WSL2 kernel 6.6.87.2, GCC 13.3, Release `-O3`, glibc malloc, thread pinned to CPU 13 (`OME_LAB_CPU=13`). The host was shared with other build and benchmark jobs (load average 8–16). |
| Reproduction command | `OME_LAB_CPU=13 build-rel/ome_alloc_lab 65536 42` |
| Correctness checks and failures | `BoundedArena`, `CountingResource`, `StoreTest` (6 stores × 3 typed tests) and 8 store-specific tests pass in Release and under ASan + UBSan, alongside the unchanged engine suites. A first version expected the PMR pool to hand back cancelled addresses first. It doesn't (finding 4), so that test now checks that it never returns to upstream. |
| Median, tail, throughput and spread | Tables below give the median of three runs' "batch" values (each the median of 11 untimed rounds). The other jobs on the host moved single cells by up to 3×. The ranking held in every run. Per-pair RDTSCP percentiles are in the raw file. They include a 22–33 ns timer floor, and timing every pair serializes the cache misses that batch runs overlap. |
| Memory use and hardware counters | Heap bytes come from `malloc_usable_size` in the replaced `operator new`. Hardware counters were not collected: `perf` is not usable inside this WSL2 kernel. |
| What surprised me and why | Findings 3 and 4: the standard pool resource is slow and doesn't reuse LIFO, and an arena's "speed" partly comes from never touching the freed object. |
| Decision and trade-offs | Keep `ObjectPool` for orders. It costs capacity × 64 bytes whether or not orders are live (8 MiB for 131,072), which is the price of zero steady-state allocation and a hard limit. Use an arena only for request-scoped data, and prefer a reserved, reused vector where one exists (as the engine's sink already does). |
| Next experiment | P19: does the pool's LIFO reuse of random slots cost locality at depth, and would a layout that keeps hot fields together help more than any allocator? P25: back the 8 MiB pool with 2 MiB huge pages. |

## Findings

**1. Steady churn: the pool never allocates and is fastest at every depth.** ns per cancel+add pair, median of three runs:

| live orders | new/delete | object pool | bounded arena | pmr pool | pmr monotonic | pmr pool/fixed |
|---:|---:|---:|---:|---:|---:|---:|
| 64 | 19.5 | **4.3** | 8.4 | 25.2 | 8.6 | 39.3 |
| 1,024 | 22.4 | **4.3** | 11.4 | 66.3 | 12.2 | 58.5 |
| 16,384 | 151.2 | **8.3** | 76.4 | 323.0 | 49.7 | 469.0 |
| 65,536 | 288.3 | **15.3** | 56.5 | 501.6 | 100.1 | 539.4 |
| malloc calls per pair | 1.000 | 0 | 0 | 0 | 0 | 0 |

New/delete makes exactly one malloc per pair. glibc's tcache makes that cheap while the working set is small (~20 ns), but at 16 K+ live orders the objects are scattered across the heap and each pair costs 150–290 ns. The pool's LIFO free list returns the slot just freed by the cancel. That slot is already in cache because the cancel read it, so the add costs almost nothing extra.

**2. Bytes per live order follow from the lifetime model.**

| store | at 1,024 live | at 65,536 live | grows with |
|---|---:|---:|---|
| new/delete | 72 B (usable size) | 72 B | live orders |
| object pool / bounded arena / pmr monotonic | 8 MiB fixed (8,192 B per live order) | 128 B | capacity, not live orders |
| pmr pool | 120 B | 78 B | peak live orders, in geometric chunks |

The fixed stores trade memory for predictability. At low occupancy a pool wastes most of its buffer, and that's the price of never calling malloc on the hot path.

**3. Exhaustion and reuse after cancellation (C = 65,536).**

| store | holds | cancel one, add one | cancel all, refill to C | mallocs during test |
|---|---:|---|---:|---:|
| new/delete | unbounded (stopped at 2C) | same address (tcache) | 65,536 | 196,609 |
| object pool | 65,536 (100%) | **same slot** | 65,536 | 0 |
| bounded arena | 65,536 (100%) | **fails** | **0** | 0 |
| pmr pool | unbounded (stopped at 2C) | different address | 65,536 | 21 |
| pmr monotonic | 65,536 (100%) | **fails** | **0** | 0 |
| pmr pool/fixed | 63,473 (96.9%) | same slot | 63,473 | 0 |

An arena with nothing live still refuses every create until `reset()`. That's correct for an arena and useless for an order book. Composing a PMR pool over a fixed buffer makes it bounded and reusing, but 3% of the budget goes to chunk headers and the geometric chunk sizes.

**4. The standard pool resource is the slowest option here.** libstdc++'s `unsynchronized_pool_resource` keeps each size's chunks in a sorted vector and a bitmap per chunk. Deallocation searches for the owning chunk. Allocation first hands out never-used blocks in the newest chunk, so a cancelled block isn't reused next (the "different address" above). Its addresses spread 1.2–1.9× wider than the live set (`addr/L` in the raw file), against 1.00 for the pool. At 65,536 live orders it cost ~500 ns per pair, worse than plain malloc. Being standard and allocation-free in steady state doesn't make it fast.

**5. Long churn: an arena cannot hide unbounded growth.** With 1,024 live orders held constant:

| store | heap after 1 K pairs | after 100 K | after 2 M | status |
|---|---:|---:|---:|---|
| new/delete | 80 KiB | 80 KiB | 80 KiB | ok |
| object pool | 4,104 KiB | 4,104 KiB | 4,104 KiB | ok |
| pmr pool | 128 KiB | 128 KiB | 128 KiB | ok |
| bounded arena (4 MiB) | 4,104 KiB, cursor 127 KiB | — | — | **failed at pair 64,513** |
| pmr monotonic (4 MiB) | 4,104 KiB | — | — | **failed at pair 64,513** |
| unbounded monotonic | 180 KiB | 6,658 KiB | **170,461 KiB** (RSS +113 MiB) | "ok" |

64,513 = 65,536 − 1,024 + 1: the arena dies at the first create past its byte budget, whatever the live count. The heap column alone hides this, because a bounded arena's heap use is flat. Only the cursor (`used()`) shows the leak. Without a bound, the same pattern grows by about 87 bytes per cancel+add pair forever: 64 for the order, plus geometric chunk slack.

**6. Where an arena does fit: request-scoped scratch.** k fill events built, read and dropped per request (median of three runs, ns per request):

| k | vector per request | reused vector (`clear()`) | pmr monotonic per request | arena `reset()` | arena peak / needed bytes |
|---:|---:|---:|---:|---:|---:|
| 1 | 41.6 (1 malloc) | **9.3** | 35.4 | 19.7 | 48 / 48 |
| 9 | 199.8 (5 mallocs) | **36.8** | 112.4 | 100.0 | 1,488 / 432 |
| 64 | 590.1 (7 mallocs) | **204.6** | 390.1 | 459.8 | 6,096 / 3,072 |
| 512 | 3,723.8 (10 mallocs) | **2,271.4** | 3,398.4 | 2,264.7 | 49,104 / 24,576 |

When lifetimes match, the arena removes every malloc and beats a fresh vector by 1.3–2.1×. A vector that grows inside an arena still abandons each old buffer, so the arena peaks at about 2× (3.4× at k = 9) the bytes it needs. A single vector reused across requests beats both, or ties the arena at k = 512, because it neither allocates nor copies after warm-up. That's what the engine's `RecordingSink` already does.

## Limitations

- The host was shared and heavily loaded during every run. Single cells moved up to 3× between runs, so compare columns within a run rather than across runs. The ranking pool < arena/monotonic < new/delete < PMR pool held in all three runs at every depth.
- A bounded arena or monotonic store touches fresh pages during each timed round, while the pool touches its pages at construction. A long-running arena would also keep touching new memory, so this cost is real for arenas. It is still part of the arena's number.
- The lab models one order store per thread. None of the stores is thread-safe, and `synchronized_pool_resource` was not measured.
