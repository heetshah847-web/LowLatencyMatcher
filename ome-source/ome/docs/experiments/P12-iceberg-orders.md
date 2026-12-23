# P12 · Iceberg orders

**Goal.** Let an order show only part of its size. A resting iceberg displays at most one *peak*. When that slice is filled, the next slice appears at the back of the queue. The hidden reserve still trades, and cancels release all of it.

## Rules (the documented behaviour)

| Situation | Behaviour |
|---|---|
| Submitting | `NewOrder.display` is the peak; 0 means an ordinary order. Only a GTC limit can be an iceberg. Market, IOC and FOK icebergs are `Invalid`. |
| Slice limit | `qty` may need at most 1,024 slices (`kMaxIcebergSlices`). Otherwise `Invalid`. This stops one order from turning a single large taker into billions of fill events. |
| Aggressive | An incoming iceberg trades its **full** size, like any order, and only the residual rests. |
| Resting | Visible = min(peak, remaining). Level totals and every `BookUpdate` count only the visible part. |
| Slice filled | The next slice, min(peak, hidden), joins the **back** of its price level with a fresh sequence number, losing time priority to orders that arrived meanwhile. A single `BookUpdate` reports the level after the refresh. |
| Cancel | `Cancelled.qty` is the whole residual, visible plus hidden. |
| Modify | `qty` is the new total. A same-price reduction cuts the hidden reserve first, then the visible slice, and keeps priority. A price change or increase re-enters the book with a fresh slice. The peak is kept. A modify that would need more than 1,024 slices is `Invalid` and leaves the order unchanged. |
| FOK against icebergs | Hidden quantity counts. With self-trade prevention, the check replays the exact rotation, because a refreshed slice can move behind the taker's own order. |
| `find(id)` | Returns the total open quantity. |

## Design decisions

**Where the hidden reserve lives.** The engine's order node is exactly 64 bytes (one cache line, `static_assert` from P7), and `NewOrder` had padding for `display` but not for a second number. Rather than grow every node to 72 bytes, a resting node's `qty` now means *visible slice*. The reserve lives in a side array indexed by pool slot ([order_book.hpp](../../include/ome/core/order_book.hpp)). Benefits:
- All existing level-total arithmetic is unchanged.
- Ordinary orders never read the side array: every access is behind a `display != 0` check.

**Snapshots must carry the visible slice.** Replaying a partly filled iceberg as a fresh `NewOrder` would show a full peak, so recovered level totals and later events would differ. Snapshots now store a `RestingOrder` record (wire type 12: the order plus its visible quantity). They're restored by `MatchingEngine::restore()`, which appends at the back of the level without matching and refuses records that are duplicates, malformed, over capacity or crossing.

**Compatibility.**
- `display` sits in previously unused bytes 44–47 of the `NewOrder` frame, so old journals decode unchanged.
- Old snapshots (`NewOrder` records) still load through the original replay path.
- New snapshots can't be read by older binaries, which stop at startup with "invalid recovery record".

**FOK with self-trade prevention.** Example:
- Book at one price: iceberg (10 shown, 90 hidden) ahead of the taker's own order of 10.
- The taker, using `CancelNewest`, fills 10 from the iceberg. The iceberg's next slice moves behind the taker's own order, which is now first in line, so the taker is cancelled.
- So a FOK for 50 must be rejected, even though 110 units rest at the price.

Summing quantities gets this wrong. `fillable()` replays the queue rotation in a ring buffer, but only when the opposite side holds an iceberg *and* the taker uses self-trade prevention. A per-side iceberg count keeps every other case on the original fast paths.

## Experiment record

| Field | Notes |
|---|---|
| Phase, date and commit | P12, 2026-12-23, first commit containing this file |
| Question and prediction | Can icebergs be added without growing the order node or slowing ordinary orders by more than 5%? Predicted yes, because the reserve is only touched behind a `display` check. |
| Baseline and single change | Baseline: the P21 commit. Change: iceberg support as described above. |
| Workload, input size and seed | Google Benchmark core suite, 10 repetitions × 0.1–0.2 s, alternating baseline and candidate runs. |
| Hardware, OS, compiler and flags | AMD Ryzen AI 9 HX 375, WSL2 6.6.87.2, GCC 13.3, Release `-O3`. |
| Reproduction command | `ome_bench --benchmark_filter='BM_(Add\|Cancel\|Match\|Sweep\|Mixed)' --benchmark_repetitions=10` on both commits, then `ome_bench_compare old.json new.json --check` |
| Correctness checks and failures | 10 new iceberg tests, run against both the optimized and tree engines. Codec round trip for the new field and record, plus a test that old frames still decode. A snapshot round-trip test. The reference model now implements icebergs independently, and a quarter of fuzzed new orders are icebergs. Over 2 M fuzz steps that produced about 172 k accepted icebergs, 122 k slice refreshes and 42 k FOK orders against iceberg sides, all matching the reference. Everything passes in Release, ASan + UBSan and TSan. A manual server run confirmed a partly filled slice survives restart exactly. |
| Mutation check | Two deliberate bugs, both caught by the differential test: a refresh that keeps priority (snapshot mismatch at request 2,304; 1,024 on the tree engine), and FOK ignoring the rotation (event mismatch at request 1,055). |
| Median, tail, throughput and spread | First attempt: **cancel 16–23% slower** (9.0 → 10.3–11.3 ns) in two runs. Moving the rare refresh code out of `subtract()` into a `noinline` function restored it (8.87 → 8.87 ns). Final: add +0–3%, cancel 0–3%, match one level +1–2%, single-level sweep +2–4% (three repeated runs), mixed flow +1–5%, deeper sweeps within noise. All under the 5% gate. |
| Memory use and hardware counters | Order node unchanged at 64 bytes. +4 bytes per pool slot (256 KiB per 65,536-order engine) for the reserve array. A FOK replay buffer is reserved on first use: 16 bytes × capacity. |
| What surprised me and why | The cancel regression came from code that cancel never executes. Adding the refresh branch made `subtract()` big enough that the compiler stopped inlining it into the cancel path. Moving the cold branch out restored the original speed. |
| Decision and trade-offs | Keep: the side array plus the `RestingOrder` snapshot record. Accept ~3% on fills that fully consume a maker, the cost of reading `display` there. Growing the node to 72 bytes was rejected without measurement, because it would make every order straddle two cache lines. |
| Next experiment | Measure the 72-byte node directly, so the rejection rests on data rather than reasoning. |

## Files

- Contracts and wire format: [types.hpp](../../include/ome/contracts/types.hpp), [codec.hpp](../../include/ome/protocol/codec.hpp)
- Engine: [matching_engine.hpp](../../include/ome/core/matching_engine.hpp), [order_book.hpp](../../include/ome/core/order_book.hpp), [object_pool.hpp](../../include/ome/memory/object_pool.hpp) (`index_of`)
- Recovery: [pipeline.hpp](../../src/net/pipeline.hpp)
- Reference and fuzzing: [reference.hpp](../../tests/reference/reference.hpp), [differential.hpp](../../tests/reference/differential.hpp)
- Tests: [iceberg.cpp](../../tests/unit/iceberg.cpp), [recovery.cpp](../../tests/unit/recovery.cpp), [net.cpp](../../tests/unit/net.cpp)
- Client: `show=PEAK` option in [client.cpp](../../apps/client.cpp)
