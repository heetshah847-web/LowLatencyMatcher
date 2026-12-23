# P21 · Hash tables for the order-ID index

**Question.** Why can a hash table with average constant-time lookup still have slow cancellations, and does the engine's choice (linear probing, backward-shift erase, Fibonacci hash, at most 50% load) hold up against the alternatives?

**Answer in one line.** The hash function matters more than the table design. An identity hash on sequential IDs gives zero collisions, yet makes a FIFO cancel scan 4,097 buckets at 8,192 live orders (1,500× slower). At production load, all three open-addressing designs perform within noise of each other once they use a mixing hash. Robin Hood hashing earns its keep only at high load or with a weak hash.

## What was built

| Piece | File |
|---|---|
| Robin Hood map: displacement stored per bucket, early-exit lookup, backward-shift erase | [robin_hood_map.hpp](../../include/ome/memory/robin_hood_map.hpp) |
| Swiss-table-style map: 7-bit tags, 16-slot SSE2 group compare, tombstones, allocation-free rebuild | [swiss_map.hpp](../../include/ome/memory/swiss_map.hpp) |
| Configurable load factor and an `erase_cost()` probe counter on the existing map (hot path unchanged) | [flat_hash_map.hpp](../../include/ome/memory/flat_hash_map.hpp), [hash_detail.hpp](../../include/ome/memory/hash_detail.hpp) |
| Production hash moved to `detail::OrderIdHash` so the lab measures exactly what the engine uses | [order_book.hpp](../../include/ome/core/order_book.hpp) |
| Equivalence tests against `std::unordered_map`: 9 map/hash combinations, wrap-around, capacity churn, tombstone rebuild | [hash_maps.cpp](../../tests/unit/hash_maps.cpp) |
| `ome_hash_lab`: depth sweep and load sweep with probe counts, untimed batch cost and per-op RDTSCP histograms | [hash_lab.cpp](../../bench/hash_lab.cpp) |
| Raw output | [p21_hash_lab.txt](../../bench/results/p21_hash_lab.txt) |

## Experiment record

| Field | Notes |
|---|---|
| Phase, date and commit | P21, 2026-12-23, first commit containing this file |
| Question and prediction | Prediction: identity hash plus sequential IDs would make *lookups* slow through clustering, and Robin Hood would beat linear probing everywhere. Both were wrong (see below). |
| Baseline and single change | Baseline: `FlatHashMap` + `OrderIdHash` (Fibonacci), 16,384 capacity, ≤ 50% load. One change per row: hash (Fibonacci / identity) or table (linear / Robin Hood / Swiss / `std::unordered_map`). |
| Workload, input size and seed | Live orders 64, 1,024, 8,192 and 16,384. IDs: sequential (`1e6 + i`), tagged (`(1e6 + i) << 8 \| 7`, a constant gateway byte) and random 64-bit. Cancel in insertion (FIFO) or seeded random order. ≥ 200,000 timed erases per cell, seed 42. |
| Hardware, OS, compiler and flags | AMD Ryzen AI 9 HX 375 (24 logical CPUs, 1 MiB L2 per core, 16 MiB L3), WSL2 kernel 6.6.87.2, 15 GiB RAM, GCC 13.3, Release `-O3`, thread pinned to CPU 0. |
| Reproduction command | `build-rel/ome_hash_lab 200000 42` |
| Correctness checks and failures | `HashMapTest` (9 typed variants × 2 tests) plus load and tombstone tests pass in Release and under ASan + UBSan. The full engine suite, including the differential fuzz at 2 M steps, passes unchanged. |
| Median, tail, throughput and spread | See the tables below. Per-op figures include a 21 ns timer floor, so the untimed `batch` column is the honest mean. Maxima of 20–500 µs appear in every row, including inserts, so they are WSL scheduling interruptions, not table behaviour. |
| Memory use and hardware counters | Linear and Robin Hood: 2 buckets per capacity slot at 50% load, 24 bytes each (Robin Hood's displacement fits where `std::optional` keeps its flag). Swiss: 8/7 slots plus 1 control byte each, doubled for the spare rebuild table. Hardware counters were not collected: `perf` is not usable inside this WSL2 kernel. |
| What surprised me and why | See findings 1 and 3. |
| Decision and trade-offs | Keep the engine as is (linear probing + Fibonacci hash at ≤ 50% load). Consider Robin Hood only if memory pressure forces load above ~70%. |
| Next experiment | A seeded hash. Client-chosen IDs plus a public, invertible multiplier allow an attacker to craft colliding IDs. Measure the cost of a keyed mix against hash flooding. |

## Findings

**1. Zero collisions can still mean O(n) cancels.** With an identity hash, sequential IDs land in one contiguous run of buckets, each at its home. Inserts stay near the timer floor (insert p99 32–43 ns), but backward-shift erase must scan to the next empty bucket before it can stop, because linear probing stores no displacement. It can't tell whether a later key needs to move back.

| 8,192 live, sequential IDs, FIFO cancel | mean buckets read | max | untimed ns/erase |
|---|---:|---:|---:|
| linear / Fibonacci (production) | 2.14 | 3 | 2.6 |
| linear / identity | 4,097.5 | 8,193 | 4,005.5 |
| Robin Hood / identity | 2.00 | 2 | 2.1 |

Cancelling in random order hides most of this: the mean drops to 8.9 buckets because the run fragments as holes open. The worst cancel still read 3,955 buckets, and p99 rose from 64 to 128 ns. A FIFO-heavy flow, such as cancelling the oldest orders first, is exactly the bad case.

**2. Robin Hood fixes that case for free, but not clustered homes.** A Robin Hood run is ordered by home bucket, so erase stops at the first entry already at home: 2 buckets regardless of run length. With *tagged* IDs, though, the constant low byte gives the identity hash only 128 distinct homes in 32,768 buckets. Many keys then share each home, and Robin Hood suffers like linear probing:

| 16,384 live, tagged IDs, random cancel | mean probe | untimed ns/erase |
|---|---:|---:|
| linear / Fibonacci | 2.15 | 3.4 |
| linear / identity | 65.5 | 120.7 |
| Robin Hood / identity | 65.5 | 102.1 |
| Swiss / Fibonacci | 1.00 group | 3.1 |
| Swiss / identity | 1.00 group | 25.7 |

Swiss/identity keeps one group per probe here, but every key gets the same 7-bit tag. The vector compare then matches all 16 slots and the map falls back to comparing keys one by one: 8× slower than with a mixing hash. Its tag scheme assumes the low bits are random.

**3. At depth, cache misses dominate probe counts.** With the production table, the mean probe count barely moves from 64 to 16,384 live sequential IDs (2.0 → 2.71 buckets), yet random-order cancels slow from 2.9 to 9.4 ns. The table at that point is 768 KiB (32,768 × 24-byte buckets) and the access pattern is random. FIFO cancels on the same table cost 3.4 ns. Without hardware counters this remains a hypothesis: the probe counts rule out clustering, which leaves memory access.

**4. `std::unordered_map` has the shortest chains and is still the slowest.** Its prime bucket count spreads even identity-hashed tagged IDs (chain length ≤ 1.5), but each erase frees a heap node: 8–46 ns per erase, roughly 4–8× the production table. It also allocates on every insert, which the engine's zero-allocation hot path forbids.

**5. Load factor: Robin Hood wins on tails, not maxima.** Holding 32,768 buckets and filling to 50 / 70 / 87%, random IDs, random cancel:

| load | linear p99 | Robin Hood p99 | linear mean probe | Robin Hood mean probe | max probe (both) |
|---:|---:|---:|---:|---:|---:|
| 50% | 320 ns | 107 ns | 2.86 | 2.47 | 22 |
| 70% | 288 ns | 236 ns | 3.92 | 3.19 | ~100 |
| 87% | 416 ns | 224 ns | 7.24 | 5.81 | 420 |

The longest erase is identical because both designs shift the same run. Robin Hood's benefit is that fewer erases come anywhere near it.

## Limitations

- WSL2 adds scheduling noise. Trust the probe counts (deterministic) and the batch medians over single p99 cells, which moved ±30% between neighbouring rows.
- Per-op timing cannot resolve a 2–5 ns operation under a 21 ns timer floor. That's why the batch column exists.
- This measures the index alone. Engine-level cancel latency also includes the price-level unlink and the book update event.
