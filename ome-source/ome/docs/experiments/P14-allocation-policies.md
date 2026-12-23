# P14 · Pro-rata and split allocation

**Goal.** Let a symbol decide how one price level is shared among its makers. FIFO (time priority) stays the default. A symbol can instead use **pro-rata** (sharing in proportion to visible size) or a **split** (a FIFO part first, then pro-rata on the rest), as some futures venues do.

## Worked example

One price level holds A=10, B=30 and C=60 (arrival order A, B, C). A market order for 33 arrives.

| Policy | A | B | C | How |
|---|---|---|---|---|
| FIFO | 10 | 23 | 0 | Time order. |
| Pro-rata | 4 | 10 | 19 | Floors 3.3→3, 9.9→9, 19.8→19 = 31. The 2 leftover lots go one each in time order: A, then B. |
| Split 40 | 10 | 10 | 13 | FIFO part floor(33·40%)=13: A 10, B 3. The other 20 are shared pro-rata over what is left (B 27, C 60): 6 and 13, and 1 leftover lot goes to B. |

A test in [allocation.cpp](../../tests/unit/allocation.cpp) checks this exact example, and so does a live server run (`ome_server … 1:prorata`, which printed fills 4/10/19).

## Rules

| Situation | Behaviour |
|---|---|
| Configuration | `Allocation{kind, fifo_percent}` per symbol, set with `MatchingEngine::set_allocation()`. It is engine configuration, not book state: a restarted server must use the same policy to replay its journal identically. |
| Quantity shared | Q = the part of the taker that executes at this price = min(taker remaining, level visible total). |
| Pro-rata | Maker i gets floor(Q · visible_i / visible_total). Leftover lots go one each to makers in time order. |
| Split NN | The first floor(Q · NN / 100) units go by time order. The rest are shared pro-rata over what each maker has left after the FIFO part. NN above 100 is `Invalid`; `split0` is pure pro-rata and `split100` is FIFO. |
| Icebergs | Only the visible slice counts. A refreshed slice joins the back of the level, and the taker then shares the level again with the new slices. |
| Self-trade prevention | Acts on the **whole level** before anything is allocated. `CancelOldest` cancels every own order at the price, then the level is shared among the rest. `CancelNewest` cancels the taker before it trades at that price. |
| FOK | Counts all non-own visible + hidden quantity. Under `CancelNewest`, any own order at a level reached stops the fill, so it is rejected exactly when execution would stop. |
| Trade price | Always the resting price, as with FIFO. |

### Why STP acts on the whole level

Under FIFO, self-trade prevention is checked as the taker reaches each maker. Pro-rata trades with every maker at the price *at the same time*, so "the next maker" doesn't exist. I considered skipping only the own order and sharing among the rest. I rejected it, because the result would depend on the taker's own size in a way no venue documents. Treating the level as one unit is simple to explain, and the reference model can implement it independently.

### Why leftover lots go in time order

Floors always under-allocate by fewer lots than there are makers, so one pass over the makers is enough. I chose time order for the leftovers because it:
- keeps a small advantage for arriving early, which is what split policies are meant to reward;
- is deterministic, which journal replay needs;
- can't hand a maker more than it shows, since every maker's floor is below its visible size whenever there is a remainder.

Largest-remainder rounding is the common alternative. It's fairer to big makers, but harder to explain in a fill report.

## Design decisions

**FIFO cost stays where it was.** The policy is read once per match. Non-FIFO symbols branch to a `[[gnu::noinline]] share()` function, so the FIFO loop body is unchanged. This applies the P12 lesson: a cold branch inside a hot function can stop it from being inlined.

**Scratch space without allocation.** `share()` needs one entry per maker (node, visible, give). The vector is reserved once to the engine's order capacity and only cleared afterwards, so the hot path still allocates nothing (the `operator new` counting test still passes).

**Independent reference.** The reference book ([reference.hpp](../../tests/reference/reference.hpp)) implements the same rules from the contract comment in `types.hpp`, using its own data structures. It isn't a copy of the engine code. The differential fuzzer now runs symbol 1 as FIFO, symbol 2 as pro-rata and symbol 3 as split 40, so every random order stream exercises all three.

**Server option.** `ome_server` takes a fourth argument such as `2:prorata,3:split40`. The pipeline applies it to every shard before the snapshot is restored and the journal replayed. Bad specs stop startup with a clear message ("allocation: use fifo, prorata or splitNN", "split percent above 100").

## Experiment record

**Question.** How much does pro-rata cost compared with FIFO, as a function of how many makers share a level?

**Prediction.** Pro-rata has to visit every maker at the level, including makers that end up with nothing, plus a second pass for leftovers. FIFO stops at the maker that finishes the taker. With a taker for half the level, I expected about 2× FIFO, growing a little with N because of the division per maker.

**Setup.** `BM_ShareFifo` and `BM_ShareProRata` in [order_book_bench.cpp](../../bench/order_book_bench.cpp). There are 32 levels of N equal 10-lot makers. Each batch sends 64 market orders, each for half a level (N·5 lots), and the time reported is per market order. GCC 13.3 -O3, Ryzen AI 9 HX 375, WSL2, 5 repetitions. Raw output is in [p14_share.txt](../../bench/results/p14_share.txt).

| Makers per level (N) | FIFO (CPU median) | Pro-rata (CPU median) | Ratio |
|---|---|---|---|
| 4 | 33.0 ns | 52.3 ns | 1.6× |
| 16 | 92.1 ns | 176 ns | 1.9× |
| 64 | 306 ns | 654 ns | 2.1× |

Standard deviations were all below 1.5% of the median.

**Result.** The prediction held. The ratio rises from 1.6× to 2.1× as N grows. At N=64 pro-rata also produces twice the fill events (every maker gets 5 lots, against 32 fully filled makers under FIFO), so a large share of the extra cost is simply output. Per fill, the two are within about 10%.

**Correctness checks.**
- 2M-step differential fuzz with all three policies: zero mismatches.
- Mutation test: changing the split's pro-rata base from "what is left" to "original visible" was caught at request 53.
- Unit tests in `allocation.cpp`, run on both the tree and the flat engine: the worked example under all three policies, random levels that must never over-allocate and must sum exactly, STP both ways, FOK, icebergs refreshing during a pro-rata fill, and invalid policies.
- Release, ASan+UBSan and TSan test suites all pass.

**What I'd do next.** The benchmark only uses equal-sized makers. A level with one huge maker and many tiny ones would show how often the leftover pass runs. A minimum-allocation rule ("ignore makers whose share would be below 1 lot"), which some venues use, would also be a natural extension.
