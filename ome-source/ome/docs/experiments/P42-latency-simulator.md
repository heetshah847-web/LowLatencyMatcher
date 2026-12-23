# P42 · Latency simulator

**Goal.** Put the real matching engine behind simulated links with separate order-entry, matching and market-data delays, so a run shows *when* every participant learns *what*. Jitter, bursts and correlated slowdowns must be configurable. A seed and an input must always reproduce the same timestamps and fills.

## Model

```text
participant --entry--> [input queue] matcher --response--> owner (acks, rejects, fills)
                                            \--feed-------> every subscriber (book updates, trades)
```

| Piece | Behaviour |
|---|---|
| Link (`Channel`) | Delay of a message sent at t = `(base + U[0, jitter] + spike? + bursts covering t) × regime(t) / 100`. Each link owns a random stream derived from the run seed and its own id, so adding a participant never shifts another link's draws. |
| FIFO | Stream links (default) never reorder: delivery is at least the previous delivery on that link. Turn `fifo` off for a datagram link. |
| Spike | Adds `spike` ns with probability `spike_ppm / 1e6`. Integer arithmetic only. |
| Burst | A scheduled window `[start, end)` that adds `extra` ns to every message sent in it. Windows add up. |
| Regime | Alternating normal and slow periods with seeded lengths. Every link and the matcher share one regime, so they slow down **together**. This is a correlated slowdown, not more jitter. |
| Matcher | One server. A request starts when it has arrived and the previous request is done. It takes `matching` + `per_event × events` ns and publishes all its events when it finishes. |
| Routing | `Accepted`, `Rejected` and `Modified` go to the sender. `Cancelled` goes to the order's owner (so an STP cancel of a resting maker reaches the maker). A `Fill` goes privately to maker and taker and publicly to every subscriber. `BookUpdate` is public only. |
| Agents | A participant may attach an `Agent`. It sees only `now()`, its own deliveries and its timers, never the engine. This is the base for P40. |

### Tie order

Items due at the same nanosecond run in this order. Information that becomes available at t is therefore visible to every decision taken at t:

1. **Done** — the matcher publishes.
2. **Deliver** — an event reaches a participant.
3. **Wake** — a timer fires.
4. **Arrive** — a request joins the matcher queue.
5. **Send** — a participant hands a request to its link.

Remaining ties go to the lower participant id, then to scheduling order. Nothing compares addresses or hashes, and nothing reads the wall clock.

### Why a portable RNG

`std::uniform_int_distribution` and friends are implementation-defined, so libstdc++ and libc++ may give different numbers for the same seed. [rng.hpp](../../include/ome/simtime/rng.hpp) uses SplitMix64 with integer-only range and probability draws. A test pins the published SplitMix64 outputs.

## Done-when checks

| Requirement | Test |
|---|---|
| A known delay gives the expected timestamps | `LatencySim.KnownDelaysGiveExactTimestamps`: entry 1000, matcher 200, response 300 and feed 500 give an ack at exactly 1500 and a book update at 1700. The second participant's links produce their own exact times. `MatcherIsASingleServerQueue` and `PerEventCostLengthensSweeps` pin queueing and service times. |
| Ties order deterministically | `SimQueue.*` (stage, participant and push order), `SimultaneousArrivalsBreakTiesByParticipantId` (time priority does not depend on scheduling order), `DeliveryAtTheSameInstantPrecedesAWakeup`. |
| Repeated runs reproduce the same fills | `LatencySimDeterminism.*`: a four-participant run with jitter, spikes, a datagram feed, a noisy matcher and a shared regime gives identical request timelines, deliveries and fingerprints, including when it is run in pieces. The `latency_sim_cli` CTest repeats this through the executable. |
| Jitter, bursts and correlated slowdowns | `SimChannel.*`, `SimBurst.*`, `SimRegime.*`: bounds and coverage of jitter, spike rate, half-open and overlapping bursts, FIFO back-pressure behind a burst, period lengths, query-order independence, and two links slowing in exactly the same periods. |

## Running it

```sh
build/ome_replay --generate p42.bin 200000 42
build/ome_latency_sim p42.bin --rate 400000 --match 500:200 --per-event 50 --entry 5000:1000
build/ome_latency_sim p42.bin --rate 400000 --entry 5000:1000 --slow 200000:800000:10000:40000:300
build/ome_bench_simtime
```

`ome_latency_sim --help` lists every option. Requests are offered on a fixed schedule, `floor(i × 1e9 / rate)`, whatever the matcher is doing. An overloaded matcher therefore shows a growing queue instead of a slower sender (no coordinated omission). Each request goes to participant `account mod N`. In the generated flow, account 1 places and cancels resting orders and account 2 sends the sweeps.

## Experiment 1 · Where does the matcher saturate?

Matcher 500 ns + U[0, 200] + 50 ns per event, entry 5 µs + U[0, 1 µs], response and feed 5 µs, 200,000 requests, seed 1. The mean service time is about 757 ns, so capacity should be about 1.32 M requests/s.

| Offered req/s | Queue p50 | Queue p99 | Queue max | Peak queue | Ack p99 | Rejects |
|---:|---:|---:|---:|---:|---:|---:|
| 200 k | 0 | 0 | 0 | 1 | 12.36 µs | 0 |
| 400 k | 0 | 0 | 106 ns | 1 | 12.36 µs | 0 |
| 600 k | 0 | 265 ns | 939 ns | 1 | 12.36 µs | 0 |
| 800 k | 0 | 691 ns | 1.36 µs | 2 | 12.36 µs | 0 |
| 1.0 M | 0 | 1.02 µs | 1.61 µs | 2 | 12.36 µs | 0 |
| 1.2 M | 180 ns | 1.31 µs | 1.71 µs | 3 | 12.43 µs | 222 |
| 1.5 M | 7.59 ms | 14.99 ms | 15.14 ms | 20,403 | 15.01 ms | 752 |

Below about 90% load the queue stays under two service times. At 1.5 M, above capacity, the backlog grows for the entire run. The last request waits 15 ms, and the run ends 15 ms after the last send. The ack p99 column hides most of this until the knee, because link delay (≈ 11 µs) dominates.

**Unexpected:** rejects appear at 1.2 M although the matcher is not saturated. The sweeps (participant 0) and the cancels (participant 1) travel on different links. Once the send interval (833 ns) drops below the entry jitter (1 µs), a sweep can overtake the cancels sent just before it. Those cancels then find their orders already filled (`Unknown`). Fills rise from 180,000 to 180,112 for the same reason.

## Experiment 2 · Correlated versus independent slowdowns

**Question and prediction.** With the same average extra delay, do independent spikes and a shared slowdown regime hurt the same way? Predicted no. A shared regime slows both participants at once, so it should preserve their relative order and cause far fewer overtaken cancels. Independent spikes should cause more.

Settings: 400 k req/s, the same matcher and links as above. *Independent*: 2.4% of link messages get +20 µs, a mean of +0.48 µs. *Correlated*: normal periods of 200–800 µs and slow periods of 10–40 µs at 300%, about 4.8% of the time at +10 µs, a mean of about +0.48 µs. Three seeds each.

| Scenario | Seed | Rejects | Fills | Entry p90 | Entry p99 | Ack p90 | Ack p99 | Ack p99.9 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| No slowdown | 1 | 0 | 180,000 | 5.90 µs | 5.99 µs | 11.65 µs | 12.36 µs | 12.56 µs |
| Independent spikes | 1 | 5,408 | 183,846 | 15.37 µs | 25.59 µs | 29.11 µs | 41.58 µs | 49.50 µs |
| Independent spikes | 2 | 5,460 | 183,940 | 15.30 µs | 25.59 µs | 29.08 µs | 41.63 µs | 49.64 µs |
| Independent spikes | 3 | 5,483 | 183,954 | 15.22 µs | 25.58 µs | 29.09 µs | 41.49 µs | 49.48 µs |
| Correlated regime | 1 | 730 | 180,394 | 5.96 µs | 17.41 µs | 12.21 µs | 33.36 µs | 34.81 µs |
| Correlated regime | 2 | 724 | 180,348 | 5.96 µs | 17.39 µs | 12.20 µs | 33.33 µs | 34.80 µs |
| Correlated regime | 3 | 676 | 180,332 | 5.96 µs | 17.35 µs | 12.16 µs | 33.14 µs | 34.74 µs |

**Result.** The prediction held. Independent spikes caused about 7.5 times as many overtaken cancels (≈ 5,450 against ≈ 710). They also caused about 3,900 fills on orders their owners had already tried to cancel. The correlated regime still causes some: a message sent just before a slow period ends can be overtaken by one sent just after.

**Surprise: head-of-line blocking.** Only 2.4% of messages are spiked, yet entry **p90** rose from 5.9 µs to 15.4 µs. On a FIFO link a 20 µs spike also holds back every message sent in the next 20 µs, about 8 at this rate. Roughly 2.4% × 8 ≈ 19% of messages are therefore late. A datagram link (`fifo = false`) would confine the delay to the spiked message, but it would reorder. The simulator lets you choose which failure to study.

## Simulator cost

`ome_bench_simtime`, 20,000 requests of the standard flow:

| Participants | Quiet links | Noisy links | Deliveries |
|---:|---:|---:|---:|
| 2 | 51 ms (395 k req/s) | 56 ms (356 k req/s) | 107–112 k |
| 8 | 112 ms (178 k req/s) | 121 ms (165 k req/s) | 318–334 k |
| 32 | 391 ms (51 k req/s) | 396 ms (50 k req/s) | 1.16–1.22 M |

Cost tracks deliveries, at about 3 M per second, because every public event is copied once per subscriber. Fingerprinting a finished run costs about 130 ns per delivery.

## Experiment record

| Field | Notes |
|---|---|
| Phase, date and commit | P42, 2026-12-23, branch `lane-k-simtime`, first commit containing this file |
| Question and prediction | Can a deterministic simulator expose latency races that a single-threaded replay hides? Predicted that correlated slowdowns would cause far fewer cross-participant reorderings than independent spikes of the same mean. Confirmed, about 7.5×. |
| Baseline and single change | Baseline: no added delay variation. Single change per row: independent spikes, or a shared regime, at equal mean extra delay. |
| Workload, input size and seed | `ome_replay --generate p42.bin 200000 42` (four symbols, 70/25/5 flow). Simulator seeds 1–3. |
| Hardware, OS, compiler and flags | AMD Ryzen AI 9 HX 375, WSL2 6.6.87.2, GCC 13.3, Release `-O3`. Timings in the tables are *simulated*, so they do not depend on the host. Only "Simulator cost" does. |
| Reproduction command | See *Running it* and the settings above each table. |
| Correctness checks and failures | 38 unit tests, plus the CLI fingerprint CTest. Every run in the tables ended with `engine().valid()`. The causality test checks sent ≤ arrived ≤ started ≤ done, one request at a time, and no delivery before its publication plus the base delay. |
| Median, tail, throughput and spread | Tables above. The three seeds agree to within 1% on reject counts and to within 0.6 µs on tail percentiles. |
| Memory use and hardware counters | Every delivery is kept so it can be traced (80 bytes each, 96 per request record). A 1 M-delivery run holds about 80 MB of deliveries. Hardware counters were not collected: the simulator is not a latency-critical path. |
| What surprised me and why | Rejects before saturation, caused by inter-link jitter rather than load. Head-of-line blocking turning 2.4% spikes into a 19% slow tail. |
| Decision and trade-offs | Keep everything integer and single-threaded for exact reproducibility. Keep all deliveries for tracing. A streaming mode that drops them after the agent callback would cut memory for very long runs. |
| Next experiment | P40: a momentum bot on top of `Agent`, with its decisions provably independent of undelivered events. Then P43, which reuses the same links for two venues. |

## Files

- [rng.hpp](../../include/ome/simtime/rng.hpp), [event_queue.hpp](../../include/ome/simtime/event_queue.hpp), [delay.hpp](../../include/ome/simtime/delay.hpp), [latency_sim.hpp](../../include/ome/simtime/latency_sim.hpp), [trace.hpp](../../include/ome/simtime/trace.hpp)
- [apps/latency_sim.cpp](../../apps/latency_sim.cpp), [bench/latency_sim.cpp](../../bench/latency_sim.cpp)
- [tests/unit/simtime.cpp](../../tests/unit/simtime.cpp), [tests/unit/latency_sim.cpp](../../tests/unit/latency_sim.cpp)
