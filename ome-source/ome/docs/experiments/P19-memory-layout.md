# P19 · Memory layout of order records

**Question.** Every layout here stores the same 64 bytes per order. Does the arrangement of those bytes (one record per order, one array per field, or a hot/cold split) change add, cancel and sweep latency as the book gets deeper? And can the change be explained by cache behaviour rather than guessed?

**Answer in one line.** Yes, but the winner depends on the operation and on how scattered the orders are in memory. Hot/cold was the best all-rounder: fastest on add in 6 of 8 cells and on sequential sweeps from 16 K orders up, at 4–4.5 L1 misses per add. From 16 K orders up, SoA made adds 1.8–2.3× slower than AoS (17–18 L1 misses each, one per array touched). It made *scattered* sweeps at depth 1.5–2.2× faster, because its dense `next[]` array keeps the pointer chase in a smaller cache level. AoS, the engine's current layout, was never far behind on add and cancel and was the slowest on scattered sweeps.

## What was built

| Piece | File |
|---|---|
| `OrderRecord` (12 fields, 64 bytes) and three stores with one accessor interface: `AosStore` (64-byte aligned records), `SoaStore` (15 arrays), `HotColdStore` (32-byte hot record: id, price, account, qty, prev, next; 32-byte cold record: the rest) | [order_layouts.hpp](../../include/ome/memory/order_layouts.hpp) |
| `Book<Store>`: one side of a tick-indexed FIFO book with 32-bit slot links, LIFO slot reuse, add / cancel / sweep and a `valid()` audit, written once for all three stores | same file |
| Unit tests per layout, plus a seeded add/cancel/sweep stream checked against an independent deque-per-tick reference: 4 seeds × 30,000 ops, fills, totals and every stored field compared | [order_layouts.cpp](../../tests/unit/order_layouts.cpp) |
| `CacheCounters`: cycles, instructions, L1d read misses and last-level (or generic) cache misses through `perf_event_open`, reported as unavailable if refused | [cache_counters.hpp](../../bench/cache_counters.hpp) |
| `ome_layout_lab`: 3 layouts × 4 depths × 2 slot histories, timed batches with counters | [layout_lab.cpp](../../bench/layout_lab.cpp) |
| Raw output, two runs | [p19_layout_lab.txt](../../bench/results/p19_layout_lab.txt) |

The engine is unchanged. This is a self-contained lab in the style of the P21 hash lab.

## Experiment record

| Field | Notes |
|---|---|
| Phase, date and commit | P19, 2026-12-23, branch `lane-h-memory`, first commit containing this file |
| Question and prediction | Prediction: SoA would win every sweep (it reads only 4 fields), hot/cold would win cancel, and AoS would win add (one line written). Only partly right. SoA lost sequential sweeps to hot/cold, and won scattered sweeps for a reason I hadn't predicted (finding 3). AoS did not win add: hot/cold beat it in 7 of 8 cells. |
| Baseline and single change | Baseline: `AosStore`, one 64-byte line per order, as in the engine's `detail::Order`. Single change: the store behind the same `Book` code. |
| Workload, input size and seed | 1,024 price levels. Depths 1,024 / 16,384 / 131,072 / 1,048,576 orders, all with quantity 10. *Sequential*: built one level at a time, so each FIFO queue occupies consecutive slots. *Scattered*: the same book after `depth` random cancel+add pairs, so LIFO reuse spreads every queue across memory. Per round: K = min(depth/4, 16,384) random cancels, K adds at random ticks, then S = min(64, depth/128) sweeps of exactly 64 makers each. 9 rounds, seed 42. |
| Hardware, OS, compiler and flags | AMD Ryzen AI 9 HX 375 (Zen 5, 48 KiB L1d and 1 MiB L2 per core, 16 MiB L3 per CCX), WSL2 kernel 6.6.87.2, GCC 13.3, Release `-O3`, pinned to CPU 13. The host was heavily shared (load average 35–39 from other jobs). |
| Reproduction command | `OME_LAB_CPU=13 build-rel/ome_layout_lab 9 42` |
| Correctness checks and failures | `LayoutTest` (3 layouts × 5 tests) passes in Release and under ASan + UBSan. The lab checks the maker count and calls `valid()` after every round, and throws if either disagrees. |
| Median, tail, throughput and spread | Under this load, medians were dominated by preemption. The lab therefore reports the fastest of 9 rounds, and the tables below take the faster of two runs (best of 18). Most cells agreed within 30% between runs. A few single cells differed 2–8× (hot/cold cancel at 131,072 sequential: 21.9 vs 192.3 ns), so read single outliers with care. Tails were not measured: every timing is a batch mean. |
| Memory use and hardware counters | 64 bytes per slot in every layout, plus a 4-byte free-list entry and 24 KiB of level array: 92 B per live order at 1,024, 69.5 at 16,384, 68.0 at 1 M. Counters: `perf_event_open` gave cycles, instructions and L1d read misses. It gave no last-level cache event on this CPU under WSL2, so the "miss" column is the generic `PERF_COUNT_HW_CACHE_MISSES` event, and its exact meaning on Zen 5 is not documented here. Counter values per op were stable between runs (±5%). |
| What surprised me and why | Finding 3: SoA's advantage on scattered sweeps comes from the pointer chase, not from reading fewer bytes. |
| Decision and trade-offs | Keep the engine's AoS node for now: it's within ~20% of the best layout on add and cancel, and changing it touches every engine path. If deep, fragmented sweeps matter, the measured direction is hot/cold plus a dense side array of `next` links, not full SoA. |
| Next experiment | Engine-level: move the 8-byte `next` pointer of `detail::Order` into a dense 4-byte slot array (the iceberg reserve already lives in a side array) and rerun the P7 sweep benchmarks. Also P25: huge pages for the 64 MiB pool at 1 M depth, where every scattered sweep step misses the TLB as well as the cache. |

## Findings

All times are ns per operation (sweep: per maker filled), the faster of two best-of-9 runs. L1 = L1d read misses per operation from run 1.

**1. Add: SoA pays one miss per array.** Add writes all 15 SoA arrays at slot `s`, so after churn each write lands on a different cold line.

| depth | AoS add | SoA add | hot/cold add | L1 misses per add (AoS / SoA / hot/cold) |
|---:|---:|---:|---:|---|
| 1,024 seq | 27.0 | 17.4 | **9.7** | 3.2 / 9.8 / 4.0 |
| 16,384 seq | 27.6 | 61.6 | **21.9** | 3.0 / 17.1 / 4.1 |
| 131,072 seq | 47.4 | 84.0 | **25.1** | 3.1 / 17.9 / 4.3 |
| 1 M seq | 53.9 | 122.2 | **48.2** | 3.2 / 18.1 / 4.5 |
| 1 M scattered | 45.8 | 97.5 | **41.3** | 3.2 / 18.1 / 4.4 |

At 1,024 orders the whole SoA book fits in L1/L2 and the misses are cheap, so SoA is still fast. From 16 K up, SoA costs 1.8–2.3× AoS. Hot/cold touches two lines per add (one hot, one cold, each shared with the neighbouring slot) and beat AoS everywhere except 16 K scattered (28.6 vs 21.1 ns).

**2. Cancel: no layout wins by much.** Cancel reads price, qty and both links of the victim, then writes one link in each neighbour. In every layout that's three random lines, so the counts converge: 4.2–4.3 L1 misses (AoS), 5.2–6.8 (SoA), 3.1–4.3 (hot/cold) from 16 K up. Times at 1 M were 62–74 (AoS), 56–58 (SoA) and 48–72 ns (hot/cold). Hot/cold was clearly fastest only at 16 K sequential (7.0 vs 10.9 ns), where its hot array (512 KiB) still fits L2 and AoS's 1 MiB doesn't.

**3. Sweep: sequential favours hot/cold, scattered favours SoA's dense links.**

| depth | AoS seq | SoA seq | hot/cold seq | AoS scattered | SoA scattered | hot/cold scattered |
|---:|---:|---:|---:|---:|---:|---:|
| 1,024 | 11.5 | **8.1** | 10.4 | **13.6** | 13.9 | 18.8 |
| 16,384 | 9.3 | 12.1 | **7.7** | 16.0 | 16.3 | 16.2 |
| 131,072 | 18.2 | 9.8 | **7.8** | 118.5 | **54.2** | 104.7 |
| 1 M | 5.8 | 5.4 | **4.7** | 151.1 | **102.6** | 127.0 |

With sequential slots a sweep streams through memory. Hot/cold reads 32 bytes per maker (0.6–0.9 L1 misses per maker, two makers per line), the hardware prefetcher keeps up, and IPC reaches 1.8–2.1 at 1 M.

With scattered slots, each maker's `next` must load before the following maker's address is known, so the sweep is a chain of dependent loads. What matters is where the chain's working set sits:

| at 131,072 orders | bytes on the chase path | fits in | scattered sweep |
|---|---:|---|---:|
| AoS: whole records | 8 MiB | L3 | 118.5 ns |
| hot/cold: hot records | 4 MiB | L3 | 104.7 ns |
| SoA: `next[]` only | 512 KiB | **L2** | **54.2 ns** |

SoA takes *more* L1 misses per maker (4.1, against 1.5 for AoS), because id, account and qty sit on other lines. Those loads are independent of the chase, so they overlap; only the `next[]` load is on the critical path. At 1 M orders `next[]` grows to 4 MiB and leaves L2, and SoA's lead shrinks to 1.5× (102.6 vs 151.1 ns). Instruction-level parallelism is nearly gone in all scattered rows (IPC 0.06–0.13).

**4. Bytes per live order vs cache behaviour.** All three layouts use the same 64 bytes per order, so the measured differences come from bytes touched per operation, not bytes stored:

| operation | AoS | SoA | hot/cold |
|---|---|---|---|
| add (writes) | 1 line | up to 15 lines | 2 half-lines |
| cancel (victim + neighbours) | 3 lines | 4 + 2 lines | 3 half-lines |
| sweep, per maker | 64 B, 1 line | 24 B over 5 arrays | 32 B, half a line |
| bytes on the scattered-sweep chase path | 64 × depth | 4 × depth | 32 × depth |

Each layout slows sharply when its chase-path bytes leave a cache level: AoS between 16 K (1 MiB) and 131 K (8 MiB), and SoA only after 131 K. Within a level, the L1 miss counts track the add and cancel times.

## Limitations

- The host ran at load average 35–39 throughout. Best-of-N timing removes most preemption, but it is optimistic and hides tails. Repeat on a quiet machine before quoting the small (< 15 ns) cells.
- 32-bit slot links instead of the engine's 64-bit pointers make every AoS and hot/cold record slightly roomier than the real node. A real engine node would not shrink further.
- The generic cache-miss counter's meaning on Zen 5 under WSL2 isn't verified. Conclusions rest on L1 misses, IPC and the timings.
