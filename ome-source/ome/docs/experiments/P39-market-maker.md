# P39 · Market maker bot

**Goal.** Run a simulated two-sided market maker against the engine. It places quotes on both sides, moves them as its inventory changes and never holds more than a hard inventory limit. A replay of the recorded order stream reports its inventory, fills, spread captured, fees and mark-to-market profit or loss, including periods when nearly all the flow comes from one side.

Everything runs in process against the real `MatchingEngine`, driven by a step counter and seeded randomness, so a surprising result can be reproduced exactly.

## Pieces

| File | Role |
|---|---|
| [ledger.hpp](../../include/ome/sim/ledger.hpp) | Position, trade cash, fees, spread captured, mark-to-market P&L. Money is fixed-point, in hundredths of a tick, so a half-tick mid is exact. |
| [market_view.hpp](../../include/ome/sim/market_view.hpp) | Aggregate depth rebuilt from public `BookUpdate` and `Fill` events. The bot never reads the engine's internals. |
| [quote.hpp](../../include/ome/sim/quote.hpp) | The quoting rule, a pure `constexpr` function. |
| [market_maker.hpp](../../include/ome/sim/market_maker.hpp) | Turns targets into `NewOrder`, `ModifyOrder` and `CancelOrder` requests and books its own fills. |
| [flow.hpp](../../include/ome/sim/flow.hpp) | Seeded background traders: passive limits, aggressive IOC limits and cancels around a hidden fundamental price. Regimes: balanced, buying, selling. |
| [simulation.hpp](../../include/ome/sim/simulation.hpp) | Runs scenario periods through one engine and records every request. |
| [replay.hpp](../../include/ome/sim/replay.hpp) | Rebuilds one account's ledger from a request stream alone. |
| [report.hpp](../../include/ome/sim/report.hpp) | The per-period P&L table, shared by runs and replays. |
| [market_maker.cpp](../../apps/market_maker.cpp) | The `ome_market_maker` program: `run`, `replay` and `sweep`. |

## Quoting rule

```text
fair        = mid of the rest of the market (own quotes removed)
              else the last trade, else the configured start price
reservation = fair - position / skew ticks          (skew 0: no skew)
bid         = floor(reservation) - half_spread
ask         = ceil(reservation)  + half_spread
bid size    = min(size, limit - position)            0 means no bid
ask size    = min(size, limit + position)            0 means no ask
post-only   = bid < best other ask, ask > best other bid
```

**Worked example** (half spread 2, size 10, limit 30, one tick of skew per 10 units). Background orders show 990 and 1010, so fair value is 1000 and the bot quotes 998 / 1002. A market sell for 4 hits the bot's bid. The bot is now long 4, so the reservation price moves to 999.6. The new quotes are 997 / 1002, with 10 units each side. The ledger shows +8.00 ticks of spread captured (4 units, 2 ticks below the 1000 mid) and a 0.04 rebate. [sim_market_maker.cpp](../../tests/unit/sim_market_maker.cpp) checks this exact sequence.

### Why the limit is hard

The bot keeps at most one order per side. Let B be its open buy units and A its open sell units. Each side is sized so that `position + B ≤ limit` and `position - A ≥ -limit` hold whenever a request is sent. A fill moves units from B (or A) into the position, one for one, so neither sum can grow between requests. The simulation checks both sums after **every engine event**, not just at the end of each step (`Report::worst_long`, `worst_short`).

## Done when

> A replay reports inventory, fills, spread captured, fees and mark-to-market profit or loss, including periods with one-sided flow.

- `ome_market_maker run --record FILE` writes every request as a 64-byte wire frame, plus `FILE.periods` with the period boundaries. The existing `ome_replay --journal FILE` accepts the recording.
- `ome_market_maker replay FILE` feeds the frames to a fresh engine. `AccountReplay` identifies the bot's orders only by account number in the `NewOrder` requests, and prints the same table as the live run.
- [sim_replay.cpp](../../tests/unit/sim_replay.cpp) records simulations through the binary codec over six seeds with buying and selling periods. It checks that the replay reproduces every live checkpoint exactly: ledger, mark and position range. [sim_report.cpp](../../tests/unit/sim_report.cpp) checks that both print identical tables.
- [sim_simulation.cpp](../../tests/unit/sim_simulation.cpp) runs heavy one-sided pressure: the bot reaches the limit on the pressured side in each one-sided period and never passes it. An independent pass over the engine's fills reconciles position, cash, fees and fill count with the ledger.

### A one-sided run and its replay

```sh
build/ome_market_maker run --periods balanced:1000,selling:1000,balanced:500,buying:1000 \
    --take 40 --bias 90 --limit 50 --skew 50 --record mm.bin
build/ome_market_maker replay mm.bin
```

```text
period     requests  fills  bought    sold    inv     inv range     spread      fees         pnl     cum pnl   1-sided
balanced       5760   1275    4510    4484     26      [-50,50]   23757.00    -89.94    14083.94    14083.94       107
selling        5196    703    2251    2246     31        [2,50]   10770.50    -44.97      107.97    14191.91        93
balanced       2876    636    2248    2272      7      [-50,50]   11719.00    -45.20     7082.70    21274.61        56
buying         5159    677    2201    2258    -50       [-50,7]   10204.00    -44.59       17.09    21291.70       122
end               1      0       0       0    -50     [-50,-50]       0.00      0.00       50.00    21341.70         0
total         18992   3291   11210   11260    -50      [-50,50]   56450.50   -224.70    21341.70    21341.70       378
```

That is the replay. The live run prints the same first four rows. Spread, fees and P&L are in ticks × units. `inv` is the position at the end of the row, and `inv range` is the lowest and highest position reached during it. `1-sided` counts fills that happened while one side of the book was empty. Those fills are measured against the last trade, because there was no mid. In both one-sided periods the bot still captured about 10,000 ticks of spread, but lost almost all of it on inventory: P&L for each period was close to zero, compared with about 14 ticks per step when flow was balanced. The `end` row is the final withdrawal of the quotes; see the limitations below.

## Design decisions

**Market data, not internals.** The bot sees only events: aggregate depth from `BookUpdate`, trades from `Fill`. Its fair value excludes its own resting quantity, otherwise it would quote around itself and never move. A randomized test checks the view against `engine.snapshot()` over 20 seeds, with icebergs.

**One request at a time.** The background flow produces one request, then reads that request's events before producing the next. A first version produced a whole step at once, and a cancel could name an order that had already filled when it arrived: 161 `Unknown` rejects in one test run.

**Move the side that is in the way first.** When the price jumps up, the new bid can be at or above the bot's old ask. If the bid moves first, it meets the bot's own ask, and self-trade prevention (`CancelNewest`) cancels it. The bot then has no bid and the next fill has no mid. The one-sided buying test found this. `requote()` now moves the ask first in that case. Both sides can never be in the way at once, because the target bid is below the target ask.

**Valuation.** A fill is valued against the mid **before** the trade, because the bot processes the `Fill` before the `BookUpdate` that follows it. `pnl(mark) = spread − fees + inventory P&L` holds exactly, so the table separates edge earned from the cost of carrying inventory.

**Determinism.** The flow uses only the raw output of `std::mt19937_64`, which the standard specifies, and never a `<random>` distribution, whose output varies between standard libraries. A golden table pins a seeded run.

## Experiment record

| Field | Notes |
|---|---|
| Phase, date and commit | P39, 2026-12-23, branch `lane-e-bots` |
| Question and prediction | How do half spread and inventory skew trade off against one-sided flow? Prediction: tight quotes win when flow is balanced and lose when it is one-sided. Skew should cut one-sided losses without changing balanced P&L much. |
| Baseline and single change | Same seeds, same background flow. Only `--spread` and `--skew` vary. |
| Workload, input size and seed | Balanced 2000, selling 1000, balanced 1000, buying 1000 steps. Four background requests per step, 40% takers, 90% from the pressured side when one-sided. Limit 50, size 10. Seeds 42–46. |
| Hardware, OS, compiler and flags | AMD Ryzen AI 9 HX 375, WSL2, GCC 13.3, Release (-O3). |
| Reproduction command | `build/ome_market_maker sweep --take 40 --bias 90 --limit 50 --skews 0,25,50,100` |
| Correctness checks and failures | All 42 `sim` tests pass, plus the `market_maker_*` CTest runs, also under ASan and UBSan. Two bugs found on the way: the self-cross on price jumps and the stale cancels described above. |

Means per seed, P&L in ticks. A **smaller** skew value means **stronger** skew (fewer units per tick), and 0 means none.

| Half spread | Skew | Fills | Spread captured | P&L balanced | P&L one-sided | Total | Worst seed |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 0 | 5666 | 52968 | 17931 | −8219 | 9712 | 6431 |
| 1 | 50 | 5817 | 67156 | 23811 | −7046 | 16765 | 13534 |
| 2 | 0 | 5107 | 80848 | 37271 | −3446 | 33825 | 31882 |
| 2 | 25 | 5263 | 95163 | 38451 | +338 | 38788 | 37688 |
| 3 | 0 | 4440 | 96954 | 47629 | −547 | 47082 | 43403 |
| 3 | 25 | 4521 | 109697 | 49655 | +3885 | 53540 | 49328 |
| 5 | 0 | 3217 | 103555 | 50500 | +1754 | 52254 | 50255 |
| 5 | 25 | 3134 | 108959 | 48794 | +7290 | 56084 | 54772 |

**Result.** The skew prediction mostly held, but the spread prediction was wrong. From a half spread of 2 upwards, skew 25 turned one-sided losses into gains. With spread 3, skew 25 moved one-sided P&L from −547 to +3,885 and also raised balanced P&L slightly, because a skewed bot sheds inventory at better prices. Tight quotes did **not** win when flow was balanced. A half spread of 1 earned the least in every regime and lost money in one-sided periods whatever the skew, because the background makers rest only 1–8 ticks from the fundamental. A 1-tick quote is at the front of every taker's path, so it trades often for little edge, and gets picked off whenever the fundamental moves. Gains level off past a half spread of 3: 5 trades 30% less for about the same total.

**Cost** ([p39_market_maker.txt](../../bench/results/p39_market_maker.txt); load average 18 during the run, so compare rows rather than absolute times):

| Benchmark | Median CPU |
|---|---|
| `quote()` | 9.6 ns |
| `BookUpdate` into the view, 8 / 64 / 512 levels | 9.0 / 13.5 / 20.8 ns |
| Requote that moves both quotes, including the engine | 456 ns |
| Simulation, bot decides every 1 / 4 / 16 steps | 3.6 / 3.9 / 4.3 M requests/s |
| Background flow and engine alone | 7.0 M requests/s |

When the bot decides every step, it sends 26% of all requests, mostly modifications, and halves simulation throughput. The `std::map` depth view costs logarithmic time per update. That doesn't matter at these book sizes.

| Field | Notes |
|---|---|
| What surprised me and why | One-sided flow did not cause large losses at the limit. It removed the profit: in one-sided periods spread captured stayed high, but inventory losses cancelled it almost exactly. Fills with no mid were also common: 378 in the run above. Heavy one-sided takers empty the background on one side, and the bot has dropped its own quote on that side because it is at the limit. |
| Decision and trade-offs | Keep the CLI defaults (half spread 2, skew 20): they trade often, which makes a short demonstration readable. For this flow the sweep favours a half spread of 3 with skew 25. The best setting depends on how far the background rests from fair value, so rerun the sweep after changing the flow. |
| Next experiment | P40 momentum bot as a second participant; P42 delays between the bot's decision and the engine, to see how stale quotes are picked off. |

## Limitations

- **The mark includes the bot's own quotes.** P&L is marked at the full-book mid, so withdrawing a quote can move the mark without any trade. In the replay above, the final `end` row shows +50 ticks for a single cancel. A mark that excludes the account's own orders would avoid this, but the replay would then have to track resting quantity per order as well.
- **In process only.** The bot assumes every request it sends is applied before the next event it sees. That holds in the synchronous simulation. The TCP server answers each client with only its own request's events, so the bot would see no market data over it. It needs the P29/P31 market data feed.
- One symbol, one bot, no latency. Fees are a flat amount per unit.
