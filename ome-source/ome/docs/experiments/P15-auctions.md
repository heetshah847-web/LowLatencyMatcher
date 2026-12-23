# P15 · Opening and closing auctions

**Goal.** Let a symbol stop continuous matching, collect orders in a **call phase**, and then trade everything that can trade at **one price**. Venues do this at the open and close, and after a halt (P17 will reuse it).

## Worked example

A call phase on symbol 1 has collected:

| Bids | Asks |
|---|---|
| 1) 101 × 30 | 3) 99 × 10 |
| 2) 100 × 20 | 4) 100 × 25 |
| | 5) 101 × 20 |

| Price | Buy at or above | Sell at or below | Volume | Imbalance |
|---|---|---|---|---|
| 99 | 50 | 10 | 10 | +40 |
| **100** | **50** | **35** | **35** | **+15** |
| 101 | 30 | 55 | 30 | −25 |

The book uncrosses at 100 for 35 units. The fills pair the best bid with the best ask, and the order that arrived first is the maker: 1 buys 10 from 3, then 20 from 4, then 2 buys 5 from 4. Order 2 keeps 15 and order 5 keeps 20, so the book no longer crosses. Then continuous trading resumes. A test in [auction.cpp](../../tests/unit/auction.cpp) checks this example.

## Rules

| Situation | Behaviour |
|---|---|
| Entering the call | `SetPhase{symbol, Auction}`. Emits `PhaseChanged{symbol, Auction, 0, 0, 0}`. Other symbols keep trading. |
| Orders during the call | GTC limits (icebergs included) are accepted and rest without matching, so the book may cross. Market, IOC and FOK orders are rejected with `Reason::Phase`. Cancels work as usual. A modify that changes price or adds size re-enters at the back of the queue without matching. |
| Uncross | `SetPhase{symbol, Continuous, reference}`. `reference` is 0 for none. |
| Clearing price | 1. most executable volume, 2. smallest \|buy − sell\| at that price, 3. closest to the reference price, 4. lowest price. Volume at p = min(bids at or above p, asks at or below p). Hidden iceberg quantity counts. |
| Events | `PhaseChanged{symbol, Continuous, price, volume, imbalance}` comes **first**, then the fills and book updates. With nothing to trade the price, volume and imbalance are all 0. |
| Pairing | The best bid head and best ask head trade at the clearing price for the smaller visible quantity, until the volume is done. The one with the earlier sequence number is the maker. An emptied iceberg slice refreshes at the back, as in continuous trading. |
| Allocation and STP | The uncross always pairs in time priority. It ignores the symbol's pro-rata setting and self-trade prevention, because an auction trades everyone at one price. |
| Bad requests | A symbol out of range, an unknown phase or a reference outside 0–65,535 is `Invalid`. Asking for the phase the symbol is already in is `Phase`. Both rejections carry order ID 0. |
| Recovery | `SetPhase` is a journaled request, so replay repeats it. A snapshot writes one `SetPhase{symbol, Auction}` record per call-phase symbol **before** the resting orders, because `restore()` refuses a crossed book in continuous trading. Snapshots from before P15 have no such records and load unchanged. |
| Wire | Type 13 `SetPhase` (symbol, phase, reference), type 14 `PhaseChanged` (symbol, phase, price, volume, imbalance). An unknown phase byte fails to decode. |

### Why only a few candidate prices need checking

Only prices from the best ask up to the best bid can trade. Over that range, "bids at or above p" only changes just above a bid price, and "asks at or below p" only changes at an ask price. So volume and imbalance are step functions. Inside each flat step, only the reference rule and the lowest-price rule can still change the answer. That means the engine only checks each level price, the tick just past it, and the reference clamped into the range. `indicative()` walks each side once to build cumulative totals, then scores the candidates with a binary search.

The reference model in [reference.hpp](../../tests/reference/reference.hpp) doesn't rely on this argument. It scores **every tick** between the best ask and the best bid using prefix sums, so a mistake in the candidate list would show up as a fuzz mismatch.

### Why PhaseChanged comes before the fills

The client needs a way to read the fills. "Uncross at 100 for 35" says what the following fills are. It also plays the same role for `SetPhase` that `Accepted` plays for a new order: the first event tells you the request succeeded. The pipeline's journal rule ("journal unless the first event is `Rejected`") then works with no special case.

## Design decisions

**One code path.** `start_auction()` and `uncross()` stay public and emit `PhaseChanged` themselves. `process(SetPhase)` validates the request and calls them. A test calling the methods directly and a client sending the request therefore produce the same events.

**The call phase is off the hot path.** The phase check in `apply(NewOrder)` is one `[[unlikely]]` branch to an out-of-line `call()`. The continuous loop is unchanged.

**The indicative price uses level totals when it can.** The first version walked every order in the crossing range, to include hidden iceberg reserve. That made `indicative()` linear in the number of resting orders (see below). Each book already counts its resting icebergs per side, because FOK uses that count. When a side has none, the level total is exact, so the walk is skipped.

**Snapshot order matters.** Writing phase records first keeps `restore()` strict. It still rejects a crossed book outside an auction, so a corrupt snapshot can't create one.

## Experiment record

| Field | Notes |
|---|---|
| Phase, date and commit | P15, 2026-12-23, branch `lane-a-matching` (benchmark in `c3eeff8`, level-total change in `d1658d4`) |
| Question and prediction | (a) How much does an order cost when it goes through a call phase and uncross, compared with matching on arrival? I expected about the same: entering a call is the cheap resting path, and the uncross makes about as many fills. (b) How does `indicative()`, which a venue publishes repeatedly during the call, scale with book size? It walks every order in the crossing range, so I expected it to be linear in orders. |
| Baseline and single change | Baseline: `indicative()` walks every order. Change: use `level.total` on a side with no icebergs. |
| Workload, input size and seed | `BM_EnterContinuous` / `BM_EnterAuction` / `BM_Indicative` in [order_book_bench.cpp](../../bench/order_book_bench.cpp). 2N limits, N bids at 100–131 and N asks at 90–121 (deterministic, no seed), reference 110, N = 64, 512, 4096. |
| Hardware, OS, compiler and flags | Ryzen AI 9 HX 375, WSL2 Ubuntu 24.04, GCC 13.3, `-O3` (Release). Other worktrees were building at the same time, so absolute times are noisy. |
| Reproduction command | `ome_bench --benchmark_filter="Enter\|Indicative" --benchmark_repetitions=5 --benchmark_report_aggregates_only=true` |
| Correctness checks and failures | See below. |
| Median, tail, throughput and spread | See the tables below. Raw output is in [p15_auction.txt](../../bench/results/p15_auction.txt). |
| Memory use and hardware counters | `indicative()` allocates two step vectors and a candidate vector per call. It isn't on the order path, and the allocation test still passes. No perf counters (WSL2). |
| What surprised me and why | The auction makes fewer fills but more events; see the result. |
| Decision and trade-offs | Keep the level-total shortcut: it is exact, small, and covered by the fuzzer. Keep the allocations in `indicative()` for now. |
| Next experiment | Reuse scratch vectors in `indicative()` to remove the fixed ~2 µs. Keep a hidden-quantity total per level, so icebergs don't force the walk. |

**(a) Per-order cost, after the level-total change.** CPU medians from two alternating runs ("run 1 / run 2"). The counters are per batch of 2N orders.

| N per side | Continuous | Through a call phase | Fills, continuous / auction | Events, continuous / auction |
|---|---|---|---|---|
| 64 | 27.2 / 34.4 ns | 43.3 / 45.5 ns | 84 / 73 | 367 / 477 |
| 512 | 28.2 / 28.0 ns | 31.7 / 29.5 ns | 693 / 566 | 2,976 / 3,748 |
| 4096 | 29.8 / 29.4 ns | 34.1 / 34.3 ns | 5,498 / 4,612 | 23,708 / 30,222 |

**(b) One `indicative()` query on the crossed call book (2N orders, about 32 levels a side), CPU medians, range over two runs.**

| N per side | Walk every order (baseline) | Level totals (change) |
|---|---|---|
| 64 | 1.27–2.29 µs | 1.37–1.43 µs |
| 512 | 4.08–5.11 µs | 1.29–1.32 µs |
| 4096 | 30.9–38.8 µs | 1.21–1.29 µs |

Within a run, standard deviations were mostly 3–10% of the median. One baseline run of `BM_EnterAuction/4096` was 2× slower than the other because of load from the other builds. Medians from alternating runs are more trustworthy than any single number here.

**Result.**
- (a) The prediction held for large books: through a call phase costs 5–15% more per order. It failed for small ones (1.3–1.6× at N=64). There, the fixed cost of one `indicative()` call (about 1.3 µs) is shared by only 128 orders, about 10 ns each.
- The auction makes **fewer** fills than continuous matching (73 against 84, 4,612 against 5,498), but about 30% **more** events. Every order in the call publishes a book update when it rests, where a crossing order in continuous trading fills instead. Every uncross fill also updates both sides of the book. Output, not the price search, is the main extra cost for large books.
- (b) The baseline `indicative()` was linear in resting orders, as predicted: about 4.5 ns per order. With level totals it is flat at about 1.3 µs, which is almost all allocation and candidate scoring. A venue publishing the indicative price after every call-phase order would have paid 30+ µs per update on a deep book. It now pays about the cost of one large sweep.
- **What surprised me:** the first benchmark run (commit `c3eeff8`) put the auction path at 1.4–1.9× continuous. Part of that was noise, and part was the order walk in `indicative()` (about 5 ns per order at N=4096). The second could be fixed exactly using a counter the book already had for FOK.

**Correctness checks.**
- Unit tests on both engines ([auction.cpp](../../tests/unit/auction.cpp)): the worked example, the tie-break rules one at a time, empty and uncrossed books, an unbalanced book, hidden iceberg quantity, the event order of `SetPhase`, and every rejection. 400 random books are checked against an exhaustive tick-by-tick search for price, volume and residuals.
- Differential fuzz ([differential.hpp](../../tests/reference/differential.hpp)): one request in 16 is a `SetPhase` on symbols 1–4, which mixes FIFO, pro-rata and split symbols. A 2M-step run had zero mismatches and about one trading uncross per 100 requests. Three mutations were each caught: making the bid always the maker (request 418), dropping the imbalance rule (1053), and dropping the reference rule (496).
- Recovery ([recovery.cpp](../../tests/unit/recovery.cpp)): a crossed call book with an iceberg recovers from the full journal and from snapshot plus tail, and uncrosses with identical events.
- Server ([net_server.cpp](../../tests/unit/net_server.cpp)): a call book survives SIGTERM (the snapshot starts with the `SetPhase` record) and then SIGKILL (journal tail). After the restart, every response matches an uninterrupted engine.
- Release, ASan+UBSan (with a 500k-step differential run) and TSan test suites all pass. TSan on this WSL kernel needs `setarch -R` (ASLR off), or it aborts with "unexpected memory mapping".

**Try it.** In `ome_client`: `auction 3`, `buy 1 3 100 5 1`, `sell 2 3 98 3 2`, `uncross 3 99` prints `symbol 3 continuous uncross 3 @ 99 imbalance 2` and then the fill.
