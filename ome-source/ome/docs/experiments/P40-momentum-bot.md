# P40 · Momentum bot

**Goal.** A simulated trader that reacts to past price movement over a configurable window. It must pay fees, live with link delays and handle rejected orders. Its decisions must provably depend only on what it has already received, and must reproduce exactly under the same input and clock.

It runs as an `Agent` inside the [P42 latency simulator](P42-latency-simulator.md). An agent never sees the engine. It receives its own deliveries at their delivery time, can send orders and can set timers.

## Rules

| Piece | Behaviour |
|---|---|
| Signal | `PriceWindow` keeps public trade prints, stamped with the time the bot **received** them. `move(now)` = latest price − latest price at or before `now − lookback`. It is empty until the history covers the whole window. |
| Trigger | Buy when `move ≥ threshold`, sell when `move ≤ −threshold`. Evaluated on every received print and on a poll timer (`poll`, until `stop`). |
| Order | `clip` units, IOC (default) or FOK, limit = last print ± `slippage`, clamped to valid prices. |
| Pacing | `cooldown` between decisions. `think` delays the send after the decision, to model compute time; one decision can be pending at a time. |
| Risk | Hard limit: `position + open buys + clip ≤ max_position`, mirrored for sells. "Open" includes orders still in flight that the bot has heard nothing about. A breach is counted as a risk refusal and nothing is sent. |
| Rejections | `Rejected` (for example FOK `Unfilled`, `Duplicate`, `Capacity`) and IOC residual `Cancelled` remove the order from the tracker. Its exposure is released and counted by reason. |
| Fees | `FeeSchedule` in basis points of notional, by role, negative for a rebate. Charges round up and rebates round down, always in the venue's favour. |
| Ledger | Integer position, cash after fees, fees, units bought and sold, and fills by role. `gross(mark)` = before fees, `equity(mark)` = after. |

### Why it cannot read the future

1. **Structure.** The bot's only inputs are `Context` (time, send, timers) and `Delivery` objects. It holds no pointer to the engine, the event queue or other agents.
2. **Guards.** `on_delivery` throws if a delivery's time differs from `now`. `PriceWindow::move` throws if it holds a print stamped after the query time.
3. **Test: divergent futures.** `MomentumNoLookahead.DecisionsBeforeTheFutureDivergesAreIdentical` runs two markets that are identical until a cut time *C*, after which the price turns. Every decision taken before *C* + feed delay is identical in both runs, for three different cut points. After that point the runs differ, and the turned market makes the bot sell.
4. **Test: delayed information.** `SlowerFeedDelaysEveryDecisionByTheSameAmount`: with constant links and an observer that never trades, adding 30 µs to the feed delay shifts every decision by exactly 30 µs.

### Why it reproduces

There is no wall clock and no randomness in the bot. The simulator's RNG is portable and seeded, and the market agents use their own seeded streams. `MomentumReplay.SameInputAndClockReproduceEveryDecision` runs a full scenario twice, with link jitter, feed spikes and a shared slowdown regime. It checks that decision logs, cash, position, fees and the run fingerprint are equal. The `momentum_cli` CTest repeats this through the executable. `LedgerReconcilesWithTheEngineFills` rebuilds the bot's ledger from the matcher's public prints and requires an exact match with what the bot booked from its private fills.

## The market

The market is in [trend_market.hpp](../../include/ome/simtime/trend_market.hpp). `FairValue` is a seeded, piecewise-linear path in integer ticks: segments of 2–8 ms, each moving ±12 ticks. A `QuotingAgent` replaces a 5-level ladder, 20 units per level, around fair value every 200 µs. `NoiseTaker`s send IOC orders every 20–120 µs; 70% of them follow the current drift and the rest are coin flips. The market agents read fair value directly as exogenous news. The bot sees only the prints they cause. A test checks that prints stay within 8 ticks of fair value.

## Running it

```sh
build/ome_momentum                         # defaults: 200 ms, IOC, 5 µs links
build/ome_momentum --market-seed 3 --feed 1000000:100000 --fok
build/ome_momentum --lookback 4000000 --decisions
build/ome_momentum --help
```

## Experiment · How much latency can momentum afford?

**Question and prediction.** The signal is a move over a 1 ms window. Predicted that feed delays well below the window would barely matter, while a delay comparable to the window would make the bot buy after the move was already over and lose money.

Defaults unless stated: 200 ms, lookback 1 ms, threshold 3, cooldown 500 µs, clip 5, limit 50, slippage 2, fees −1 / +2 bps, entry and response 5 µs ± 2 µs, link seed 1, market seeds 1–5. P&L is in ticks, marked at the final fair value.

### Feed delay

| Bot feed delay | Gross P&L per seed (1 / 2 / 3 / 4 / 5) | Mean gross | Mean fees | Mean net |
|---|---|---:|---:|---:|
| 1 µs | 433 / −730 / 1,552 / 250 / −253 | +250 | 503 | −252 |
| 5 µs ± 2 | 879 / −1,047 / 1,479 / −112 / −29 | +234 | 502 | −268 |
| 50 µs ± 10 | −201 / 200 / 1,672 / −519 / −315 | +167 | 503 | −336 |
| 200 µs ± 20 | −734 / −292 / 1,698 / 399 / 153 | +245 | 495 | −250 |
| 1 ms ± 100 µs | −1,442 / −594 / −1,496 / −2,370 / −1,689 | **−1,518** | 469 | **−1,987** |

The prediction held. Up to 200 µs, a fifth of the window, the edge is unchanged within the seed-to-seed spread. Gross is slightly positive (≈ +240), but fees (≈ 500) take all of it. At 1 ms, equal to the window, gross is negative for **every** seed: the bot buys moves that are already finished. The spread between seeds (≈ ±1,000) is far larger than the differences up to 200 µs. Five seeds therefore cannot rank those settings, but they do separate 1 ms clearly.

### Lookback window (feed 5 µs)

| Lookback | Gross, sum of 5 seeds | Net, sum of 5 seeds |
|---:|---:|---:|
| 250 µs | −10,596 | −13,134 |
| 1 ms | +1,170 | −1,339 |
| 4 ms | +5,648 | **+3,441** |

A short window mostly sees the bid-ask bounce between quote refreshes, which is noise, so the bot pays the spread for nothing. A 4 ms window matches the 2–8 ms trend segments, and it is the only setting that is net profitable after fees.

### IOC versus FOK under latency (sum of 5 seeds)

| Feed | Order type | Decisions | Taker fills | Rejects | IOC residuals cancelled |
|---|---|---:|---:|---:|---:|
| 5 µs | IOC | 1,380 | 1,507 | 0 | 0 |
| 5 µs | FOK | 1,380 | 1,507 | 0 | 0 |
| 1 ms | IOC | 1,486 | 1,400 | 0 | 210 |
| 1 ms | FOK | 1,466 | 1,326 | **225** | 0 |

With fresh data, slippage of 2 ticks always finds the 5 units. With a 1 ms feed, the last print is stale. An IOC order then fills partly and cancels the rest (210 residuals); the same order as FOK is rejected outright (225 rejects). Both paths release the exposure correctly. The 225 rejections are visible in the report and in `OrderTracker::rejects(Reason::Unfilled)`.

## Experiment record

| Field | Notes |
|---|---|
| Phase, date and commit | P40, 2026-12-23, branch `lane-k-simtime`, first commit containing this file |
| Question and prediction | Does feed latency below the observation window hurt momentum? Predicted no until it approaches the window. Confirmed: flat to 200 µs, strongly negative at 1 ms. |
| Baseline and single change | Baseline: the defaults above. One change per table: feed delay, lookback, or order type. |
| Workload, input size and seed | Synthetic trending market, 200 ms simulated, about 26,000 requests per run. Market seeds 1–5, link seed 1. |
| Hardware, OS, compiler and flags | AMD Ryzen AI 9 HX 375, WSL2 6.6.87.2, GCC 13.3, Release. All results are in simulated time, independent of the host. A 200 ms run takes about 0.1 s of wall time. |
| Reproduction command | `ome_momentum --market-seed M [--feed B:J] [--lookback NS] [--fok]` for M = 1–5 |
| Correctness checks and failures | 32 P40 tests: fees and ledger, tracker, window (brute-force comparison), bot behaviour, rejection paths, no-lookahead, replay and ledger reconciliation. Plus the CLI repeat test. All pass in Release and under ASan + UBSan. |
| Median, tail, throughput and spread | Tables above. Seed-to-seed spread is about ±1,000 ticks of gross P&L, so only differences larger than that are claimed. |
| Memory use and hardware counters | Not relevant: the bot keeps a window of prints and its live orders, both small. |
| What surprised me and why | The 250 µs window loses ten times as much as the 1 ms window gains. A window shorter than the quote refresh interval measures quote bounce, not trend. |
| Decision and trade-offs | Keep the exposure check pessimistic (in-flight orders count fully). It caused 333 risk refusals in the default run, but it can never breach the limit on stale information. |
| Next experiment | More seeds and a confidence interval for the small-latency rows. P43: the same bot routing between two venues with different delays. |

## Files

- [ledger.hpp](../../include/ome/simtime/ledger.hpp), [order_tracker.hpp](../../include/ome/simtime/order_tracker.hpp), [price_window.hpp](../../include/ome/simtime/price_window.hpp), [momentum.hpp](../../include/ome/simtime/momentum.hpp), [trend_market.hpp](../../include/ome/simtime/trend_market.hpp), [momentum_scenario.hpp](../../include/ome/simtime/momentum_scenario.hpp)
- [apps/momentum.cpp](../../apps/momentum.cpp), [tests/unit/momentum.cpp](../../tests/unit/momentum.cpp)
