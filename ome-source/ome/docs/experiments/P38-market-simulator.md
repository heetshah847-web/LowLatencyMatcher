# P38 · Synthetic market simulator

**Goal.** Generate realistic, seeded order flow (adds, cancels, price changes and sweeps) with configurable order size, spread, activity bursts and price concentration, and drive the engine with it.

**Done when** the same seed reproduces the same stream, and the observed distributions match the configured scenario within declared tolerances.

## What it consists of

| Piece | File | Role |
|---|---|---|
| Random source | [random.hpp](../../include/ome/sim/random.hpp) | xoshiro256** seeded by SplitMix64, with its own uniform, chance, geometric and exponential draws |
| Scenario | [scenario.hpp](../../include/ome/sim/scenario.hpp) | Every parameter a stream depends on, its validation, and five presets |
| Generator | [generator.hpp](../../include/ome/sim/generator.hpp) | Turns a scenario and seed into timed requests; optional closed-loop feedback |
| Checks | [stats.hpp](../../include/ome/sim/stats.hpp) | Collects the stream's statistics and compares each with the scenario |
| Tool | [sim.cpp](../../apps/sim.cpp) | `ome_sim`: lists presets, writes streams for `ome_replay`, prints the checks |
| Experiment | [sim_latency.cpp](../../bench/sim_latency.cpp) | `ome_sim_latency`: engine latency per scenario |

## The model

Each arrival:
1. **Clock.** A two-state Markov chain (calm or burst) may switch state, then an exponential gap with that state's mean is added to a simulated nanosecond clock. Nothing reads the host clock.
2. **Symbol and drift.** A uniform symbol is drawn. With probability `drift`, that symbol's mid moves one tick.
3. **Kind.** Add, cancel, modify or sweep, by the configured per-million mix.
4. **Request.**
   - *Add:* a GTC limit `half_spread + d` ticks from the mid, where `d` is geometric with success probability `concentration`. Size is `1 + geometric(1/mean_size)`, so the mean is exactly `mean_size`.
   - *Cancel:* a uniformly chosen order the generator believes is resting.
   - *Modify:* moves a believed-resting order 1–3 ticks either way. It may cross and trade.
   - *Sweep:* a market IOC with mean size `sweep_mean`, which can walk several levels.

| Preset | Differs from calm by |
|---|---|
| calm | (baseline: 55% adds, 30% cancels, 10% modifies, 5% sweeps, 10 µs mean gap) |
| bursty | Half of arrivals in a burst state with 200 ns gaps |
| concentrated | `concentration` 0.8: most adds at the inner price |
| wide | `concentration` 0.02 and a 5-tick half spread: deep, sparse books |
| sweepy | 20% sweeps of mean size 120, fewer cancels |

## Design decisions

**Not using `<random>` distributions.** `std::uniform_int_distribution`, `std::exponential_distribution` and the rest are implementation-defined. The same seed gives different numbers under libstdc++, libc++ and MSVC, so "same seed, same stream" would hold only on one toolchain. The generator, the bias-free bounded draw (Lemire's multiply-shift with rejection) and the inverse-transform geometric and exponential draws are all written out. The integer draws are bit-exact on every platform. The two continuous draws call `std::log`. glibc rounds it correctly, but another libm could differ in the last bit and, very rarely, change one draw. This caveat is written in the header.

**Open loop and closed loop.** A generator can't know which orders have traded unless it sees the engine's events:
- *Open loop:* the stream is a pure function of scenario and seed. Cancels and modifies target orders the generator placed and hasn't cancelled, so some targets have already traded. A 1M-request bursty stream replayed through `ome_replay` gets 435,730 `Unknown` rejects.
- *Closed loop:* every engine event goes to `observe()`, which keeps the believed book exact. Across every preset, 60k requests produced zero rejects, and the believed book equalled the engine's snapshot at every checkpoint. The stream then depends on the engine too, which is still deterministic.

**Fallbacks keep each draw's meaning.** With nothing resting, a cancel or modify falls back to an add. At the live-order budget, an add falls back to a cancel. Each arrival records both what was *drawn* and what was *emitted*. The mix check uses the drawn kind, which is independent of book state, so the fallbacks don't bias it.

**Tolerances are declared, not tuned.** Every check is the expected value ± five standard errors of the observed statistic, so a correct generator fails a given check about once in 1.7 million runs. Two details:
- *Burst share:* consecutive states are correlated. For a two-state chain with switch probabilities a and b, the variance of the observed share is inflated by (1 + λ) / (1 − λ), where λ = 1 − a − b. For bursty (a = b = 0.5%) the factor is 199, which widens the tolerance about 14×. Leaving it out made the check fail on correct streams.
- *Size means:* checked only when the cap is at least 20× the mean, where truncation is negligible (P(G ≥ 19·mean) ≈ e⁻¹⁹). The share of size-1 orders is checked always.

To show the tolerances aren't vacuous, each non-calm preset's stream is checked against the calm scenario, and every one fails.

## Verification

- **Determinism:** the 100k-request fingerprint of every preset is pinned in [sim_replay.cpp](../../tests/unit/sim_replay.cpp). Two closed-loop runs through the engine give identical requests and events. Different seeds give different streams.
- **Random source:** SplitMix64 matches its published reference outputs, and a 1,000-draw sequence hash is pinned. Uniformity is chi-square tested, and each distribution's mean is checked at 5σ.
- **Distributions:** all 11–13 checks pass for every preset over 400k arrivals.
- **Correctness on realistic flow:** [sim_flow.cpp](../../tests/reference/sim_flow.cpp) drives the optimized engine, the baseline engine and the independent reference model with every preset, comparing every event and periodic snapshots. The random differential fuzzer draws prices from only 16 ticks with tiny sizes. Simulated flow adds a moving mid, deep queues and multi-level sweeps. A planted fill-price bug was caught within 203–332 requests on calm, bursty, concentrated and sweepy (the wide result was cut from my output, so I can't confirm it).
- Release and ASan+UBSan test suites pass.

## Experiment record

**Question.** How does the shape of the flow change engine latency, with the engine code held fixed?

**Prediction.**
- *Concentrated* should be the fastest: few levels, hot cache lines.
- *Wide* should be the slowest: thousands of sparse levels and a working set far beyond L1/L2.
- *Bursty* should match calm. The engine never sees timestamps, and with identical draws per arrival, calm and bursty send *the same requests* with different times. That makes the pair a free negative control: any difference between them is noise.
- *Sweepy* should cost more per sweep but leave a thin book.

**Setup.** `ome_sim_latency 1000000`: each preset with 4 symbols and seed 42 is recorded in closed loop. Each is then replayed into a fresh engine twice (one warm-up run, one measured), timing every request with RDTSCP on a pinned core. GCC 13.3 -O3, Ryzen AI 9 HX 375, WSL2. **The machine was shared with other build jobs (load average about 8)**, so the tails are unreliable. Raw output of three runs is in [p38_sim_latency.txt](../../bench/results/p38_sim_latency.txt).

| Scenario | Book at end | p50 (3 runs) | p99 (3 runs) |
|---|---|---|---|
| calm | 523 orders, 111 levels | 65 / 76 / 65 ns | 364 / 408 / 248 ns |
| bursty | identical to calm | 54 / 87 / 54 ns | 216 / 452 / 238 ns |
| concentrated | 81 orders, 29 levels | 65 / 76 / 65 ns | 268 / 344 / 238 ns |
| wide | 19,952 orders, 1,870 levels | 119 / 150 / 108 ns | 688 / 752 / 568 ns |
| sweepy | 20 orders, 15 levels | 76 / 76 / 76 ns | 376 / 388 / 292 ns |

**Result.**
- **Wide is the one real effect:** about 1.7–2× calm's p50 and about 2× its p99, in every run. With 20k resting orders, cancels and modifies touch order nodes and levels spread over far more memory than the other scenarios use. The order store alone holds 20k × 64 bytes, about 1.3 MB, which overflows L2. I couldn't confirm the cache-miss explanation because hardware counters don't work under WSL2.
- **Concentrated vs calm: no measurable difference.** The prediction was wrong, or the effect is too small to see: both books are small enough to stay in cache.
- **Calm vs bursty:** p99 differed by up to 2× between runs of the *same requests*. That is the noise floor on this loaded machine, and it's larger than every scenario effect except wide. Without the control pair, I would have reported a bursty-flow effect that doesn't exist.
- **Bursts can't matter in process.** They only change *when* requests arrive. They would matter through a queue (gateway → matcher) under offered load, where a burst builds a backlog. That needs a time-driven sender measured from the scheduled send time (coordinated omission), which is P42 territory.

**What I'd do next.**
- Re-run on an idle machine with 10+ alternating repetitions and confidence intervals.
- Sweep `max_live` to find the book depth where latency starts climbing.
- Replay bursty streams through `ome_loadgen` at their simulated timestamps to measure queueing delay.
