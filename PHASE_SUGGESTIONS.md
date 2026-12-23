# Order matching engine · Phase suggestions

**P12–P50 · 39 proposed extensions · C++20 · CMake · Linux and WSL2**

Use this file as a checklist for building a miniature electronic exchange. The first 12 phases describe the existing project. Everything from P12 onward is a proposed experiment or feature. Phase numbers identify the work. You can choose the order to suit your interests and hardware.

**Start with P21 on your Windows laptop using WSL2.** Take the current order ID index, change one detail of its hash function, and measure cancel latency as the book gets deeper. This experiment uses the existing engine and needs no special hardware.

## Roadmap at a glance

| Phases | Focus | What you will produce |
|---|---|---|
| [P0–P11](#existing-project) | Existing project | A tested baseline to keep for comparison |
| [P12–P18](#matching-and-risk) | Matching and risk | More order types, auctions, risk limits and accounts |
| [P19–P28](#performance-engineering) | Performance engineering | A repeatable benchmark lab and evidence for each optimization |
| [P29–P36](#networking) | Networking | Order entry and market data over several transports |
| [P37–P43](#market-simulation) | Market simulation | Replay, simulated traders, multiple venues and a terminal dashboard |
| [P44–P50](#distributed-systems) | Distributed systems | Replicas, failover, consensus and fault-injection tests |

[Six-month learning plan](#six-month-learning-plan) · [First experiment](#first-experiment) · [Benchmark lab](#benchmark-lab) · [Experiment record](#experiment-record)

## Existing project

| Phase | What you can reuse |
|---|---|
| P0 | Integer prices, price-time priority, limits, markets, IOC, FOK and cancel |
| P1 | Request and event contracts, C++20 event sinks and CMake targets |
| P2 | Modification rules, live ID uniqueness, self-trade prevention and book updates |
| P3 | Independent reference model, differential tests, invariants and book fuzzing |
| P4 | Object pool, flat hash map, SPSC queue and thread affinity helpers |
| P5 | Fixed-size binary protocol, round-trip tests and decoder fuzzing |
| P6 | Google Benchmark suite, latency histogram, workload generator and comparison tool |
| P7 | Pooled orders, tick-indexed price levels and bitmap search |
| P8 | TCP server, client library, interactive client and load generator |
| P9 | Binary journal, snapshots, replay and asynchronous logging |
| P10 | Symbol shards, matching threads, journal writer and publisher |
| P11 | Integration tests, kill-and-restart recovery, documentation and CI configuration |

## Six-month learning plan

Treat each month as a theme. The middle column is a practical first pass. The last column gives you room to go deeper. Keep a working version at the end of each month.

| Month | Main project | Further experiments |
|---|---|---|
| 1 · Data structures | Reproduce the baseline, build the benchmark lab, compare hash tables and allocators in P21 and P20 | P19 memory layouts |
| 2 · CPU behavior | P22 cache alignment, P24 branches, P27 compiler settings and P28 scheduling | P23 SIMD, P25 huge pages and P26 NUMA where supported |
| 3 · Exchange rules | P12 iceberg orders, P14 allocation policies and P16 risk checks | P13 stops, P15 auctions, P17 halts and P18 balances |
| 4 · Communication | P29 market data and P34 shared memory, compared with the existing TCP path | P30–P33 protocols and asynchronous I/O, P35–P36 buffer and NIC experiments |
| 5 · Simulated market | P38 synthetic traffic, P41 reconstruction, P39 market maker and the dashboard | P37 historical replay, P40 momentum trader, P42 delays and P43 multiple venues |
| 6 · Recovery | P45 state checks, P44 replicas and P49 fault injection | P48 replicated log, P47 consensus, P46 automatic failover and P50 routing |

**WSL2 setup.** Keep the repository under the Linux home directory, for example `~/ome`. Use Release builds for measurements and separate sanitizer builds for correctness. Record the WSL kernel, CPU model, CPU allowance, memory limit and power mode. Keep the laptop plugged in and repeat tests under similar load.

**Hardware-dependent work.** Check the features visible inside Linux before using SIMD, large pages, multicast, hardware counters or io_uring. Save NUMA placement, physical network measurements and DPDK for a suitable native Linux machine if WSL2 cannot expose the required hardware. Mark unavailable measurements as unavailable.

## First experiment

**Question.** Why can a hash table with average constant-time lookup still have slow cancellations?

1. **Reproduce the existing baseline.** From the repository root, build and run the current tools. The commands below assume CMake, a C++20 compiler with `std::format` support and the normal project dependencies.
2. **Predict the result.** Write down what you expect when consecutive order IDs occupy neighboring buckets in a linear-probing table with backward-shift deletion.
3. **Change one variable.** In an experimental build, compare the current multiplicative ID hash in `include/ome/core/order_book.hpp` with an identity hash. Keep the table capacity, insertion order, price distribution and allocator fixed.
4. **Measure.** Use the same capacity of 16,384 live orders and test 64, 1,024 and 8,192 resting orders. Cancel in insertion order and then in a seeded random order. Count buckets examined per erase in a separate instrumented run.
5. **Explain.** Plot or tabulate p50, p99 and maximum probe length beside cancellation time. Check whether the pattern changes with random IDs. Save a failing seed if either version disagrees with the reference model.

### Commands available today

```sh
cmake -S . -B build-rel -DCMAKE_BUILD_TYPE=Release
cmake --build build-rel -j2
ctest --test-dir build-rel --output-on-failure
build-rel/ome_latency_baseline
build-rel/ome_latency
build-rel/ome_bench_baseline --benchmark_filter=BM_CancelOrder --benchmark_repetitions=10 --benchmark_out=tree.json --benchmark_out_format=json
build-rel/ome_bench --benchmark_filter=BM_CancelOrder --benchmark_repetitions=10 --benchmark_out=flat.json --benchmark_out_format=json
build-rel/ome_bench_compare tree.json flat.json
```

The tree-versus-flat comparison changes several structures together. It establishes a starting point. To isolate the hash function, add the two flat-table variants from step 3 to the same benchmark. The existing latency tools report the mixed workload. Add per-cancel timing for this experiment.

## Matching and risk

Update the reference model alongside each new rule. Before changing the engine, write a small example with the exact expected event sequence. If a feature adds persistent fields, update the wire format, journal and snapshot readers together and document version compatibility.

- [ ] **P12 · Iceberg orders** — Track displayed quantity, hidden reserve and peak size. Define whether a refreshed slice loses time priority.  
  **Done when** a 10,000-unit order with a 100-unit peak never displays more than 100, cancellations release the entire residual, and an intervening order fills in the documented order.

- [ ] **P13 · Stop-loss and stop-limit orders** — Store dormant orders by trigger price. Choose a trigger source, such as last trade, and queue activated orders in deterministic sequence.  
  **Done when** a gap through several triggers activates each once, a stop-limit respects its price, and a cascade replays identically without recursive matching.

- [ ] **P14 · Alternative allocation algorithms** — At the best eligible price, compare FIFO, pro-rata and a configurable FIFO/pro-rata split. Specify integer rounding and the rule for leftover lots.  
  **Done when** no maker receives more than its available quantity, allocated lots sum to the executable quantity, and a worked example shows who gains priority under each policy.

- [ ] **P15 · Opening and closing auctions** — Collect eligible orders, select a single price that maximizes executable volume, and define tie-breakers for imbalance and reference-price distance.  
  **Done when** a slow exhaustive calculation agrees on clearing price, volume and residuals for ties, empty sides and unbalanced books.

- [ ] **P16 · Pre-trade risk management** — Check maximum order size, notional, open exposure and position limits. Reserve exposure before accepting an order and release it on fills, reductions or cancellations.  
  **Done when** boundary and overflow cases fail safely, rejected modifications leave the original order intact, and simultaneous requests on two shards cannot exceed one account limit.

- [ ] **P17 · Circuit breakers** — Define trading, halted and reopening states. Specify how new orders, modifications and cancels behave in each state. Reuse P15 for reopening if desired.  
  **Done when** a simulated price move causes exactly one halt, no fills occur during the halt, and replay reproduces the same transition sequence.

- [ ] **P18 · Fees, balances and positions** — Maintain an integer or fixed-point ledger for buyers, sellers and the fee account. Define rounding, maker/taker fees and how partial fills are charged.  
  **Done when** cash and units reconcile after every trade, all reservations reconcile with P16, and journal recovery produces identical balances.

## Performance engineering

Use the [benchmark lab](#benchmark-lab) for every phase. Record a negative result when an experiment costs more memory, increases latency or adds complexity without a useful gain.

- [ ] **P19 · Memory layout** — Compare an array of structures, separate arrays for each field, and a split between frequently and rarely accessed fields.  
  **Done when** you can relate bytes per live order and cache behavior to add, cancel and sweep latency at several book depths.

- [ ] **P20 · Custom allocators** — Compare ordinary allocation, the existing object pool, a bounded arena and C++ polymorphic memory resources (PMR). Match the allocation strategy to object lifetimes.  
  **Done when** you have measured allocation counts, memory high-water marks, reuse after cancellations and pool exhaustion. Include a long churn test so an arena cannot hide unbounded growth.

- [ ] **P21 · Hash table implementations** — Compare the current linear-probing map with `std::unordered_map`, Robin Hood hashing and a Swiss-table-style implementation. Begin with the [hash experiment](#first-experiment).  
  **Done when** lookup, insert and erase pass randomized equivalence tests and you can explain the effect of load factor, clustered keys and deletion order on p99.

- [ ] **P22 · Cache lines and false sharing** — Compare adjacent and separately aligned producer/consumer counters. Keep the queue algorithm and thread placement fixed.  
  **Done when** a two-thread test reports messages per second, handoff latency and memory overhead. Verify ordering with ThreadSanitizer.

- [ ] **P23 · SIMD acceleration** — Pick a batch operation with independent inputs, such as validating quantities or scanning price blocks. Compare scalar code with AVX2 and, where available, AVX-512.  
  **Done when** the scalar fallback works, all paths agree for odd-sized batches and boundary inputs, and you know the smallest batch size where vectorization helps.

- [ ] **P24 · Branch prediction** — Compare a readable conditional implementation with a branchless alternative for one hot decision. Vary the ratio of predictable to unpredictable inputs.  
  **Done when** you have inspected the compiler output and can compare cycles, branch misses where available, and elapsed time for both distributions.

- [ ] **P25 · Huge pages** — Compare ordinary 4 KiB pages with 2 MiB huge pages on a sufficiently large order pool. Verify the actual backing pages in Linux.  
  **Done when** you have separated initial page faults from warmed-up latency and recorded memory use and translation lookaside buffer misses where available.

- [ ] **P26 · NUMA placement** — On a machine with multiple memory nodes, compare a worker reading local and remote memory. Control CPU affinity and first-touch allocation.  
  **Done when** you can verify CPU and memory placement and report the impact on single-shard and cross-shard workloads.

- [ ] **P27 · Compiler optimization** — Compare GCC and Clang with `-O2`, `-O3`, link-time optimization and profile-guided optimization. Train profiles on a different stream from the evaluation stream.  
  **Done when** every build passes the same tests and you have compared latency, throughput, executable size and build time.

- [ ] **P28 · Thread scheduling** — Compare continuous spinning, the current adaptive polling strategy and blocking waits. Include quiet periods, bursts and sustained load.  
  **Done when** your report shows idle CPU use, wake-up delay, p99 and throughput with both dedicated cores and fewer available CPUs than workers.

## Networking

Use the same encoded request stream and response validation for each transport. Compare a direct call, SPSC handoff, shared memory, a Unix domain socket, TCP loopback, physical-network TCP and kernel bypass. Keep durability and batching settings visible in every result.

- [ ] **P29 · UDP multicast market data** — Publish sequenced book changes to multiple subscribers. Provide a snapshot and recovery path for missed messages.  
  **Done when** deliberate packet drops, duplicates and reordering are detected and a subscriber can resynchronize to the publisher's state.

- [ ] **P30 · FIX session and order entry** — Choose a FIX version and document a small supported message set. Map logon, heartbeat, new order, cancel, replace and execution reports to engine contracts.  
  **Done when** fixtures cover valid and malformed messages, sequence gaps and reconnects, and a resent command cannot create a duplicate execution.

- [ ] **P31 · ITCH-style market data** — Define a compact binary feed with add, execute, cancel, delete and replace messages. Include a field layout and golden byte fixtures.  
  **Done when** a decoder handles truncated and unknown messages safely and P41 can reconstruct visible orders from a recorded feed.

- [ ] **P32 · OUCH-style order entry** — Build a compact binary order-entry adapter with client tokens, acknowledgments, rejects and execution notifications.  
  **Done when** equivalent requests through the existing protocol and this adapter generate the same business events. Compare encoded bytes and codec latency.

- [ ] **P33 · io_uring networking** — Add an asynchronous Linux transport beside epoll. Track buffer ownership until completion and handle disconnects with outstanding operations.  
  **Done when** both paths pass fragmentation and reconnect tests and you can compare CPU use, system calls per request and p99 at several connection counts.

- [ ] **P34 · Shared-memory IPC** — Run the gateway and matcher as separate processes using a shared-memory ring. Use offsets or fixed records so different virtual addresses work.  
  **Done when** wraparound, full queues and peer restarts are tested, and the same stream produces identical events through shared memory and TCP.

- [ ] **P35 · Zero-copy communication** — Trace copies from receive to decode, match and publish. Replace one copy at a time with a bounded buffer pool or a borrowed view with explicit lifetime.  
  **Done when** a slow reader cannot observe recycled bytes and you have measured copies, retained memory and latency by message size.

- [ ] **P36 · DPDK and kernel bypass** — On a dedicated Linux test host with a supported NIC, build a packet-processing prototype. Keep management traffic on a separate interface.  
  **Done when** you can compare equivalent packet workloads, packet loss, CPU cost and tail latency. Label transport guarantees and protocol differences.

## Market simulation

Keep simulated trading isolated from live accounts. Drive the simulation with an explicit clock and seeded randomness so you can reproduce a surprising result.

- [ ] **P37 · Historical market replay** — Import a licensed sample such as LOBSTER, Nasdaq TotalView-ITCH, FI-2010 or a public cryptocurrency feed. Record the source, timestamp units, event coverage and gaps.  
  **Done when** you can reproduce published depth or trades at selected checkpoints. Use aggregated data for depth comparisons only. Exact FIFO requires sufficient order-level history.

- [ ] **P38 · Synthetic market simulator** — Generate seeded additions, cancellations, price changes and sweeps. Vary order size, spread, activity bursts and price concentration.  
  **Done when** the same seed reproduces the same stream and observed distributions match the configured scenario within declared tolerances.

- [ ] **P39 · Market maker bot** — Place two-sided simulated quotes, adjust them as inventory changes and enforce a hard inventory limit.  
  **Done when** a replay reports inventory, fills, spread captured, fees and mark-to-market profit or loss, including periods with one-sided flow.

- [ ] **P40 · Momentum bot** — React to past price movements using a configurable observation window. Include delays, fees and order rejection.  
  **Done when** the bot cannot read future events and its decisions reproduce exactly under the same input and clock.

- [ ] **P41 · Market data reconstruction** — Build an independent subscriber that applies public events to a local book. Begin with aggregate depth, then add order-level reconstruction with P31.  
  **Done when** the subscriber matches the engine's visible depth at checkpoints and explicitly marks its book stale after a sequence gap.

- [ ] **P42 · Latency simulator** — Schedule separate order-entry, matching and market-data delays. Model jitter, bursts and correlated slowdowns.  
  **Done when** a known delay produces the expected simulated timestamps, ties have deterministic ordering and repeated runs reproduce the same fills.

- [ ] **P43 · Multiple simulated exchanges** — Run two independent venues with different fees, depth and delays. Add a router that sees only market data delivered to it.  
  **Done when** you can explain a routing decision from the visible quotes and reconcile partial fills, fees and remaining quantity across venues.

### Terminal dashboard

Build an optional C++ executable called `ome_dashboard` with FTXUI or ncurses after P41. Run it in a separate process. Feed it a bounded stream of snapshots or sequenced updates.

| Panel | Display |
|---|---|
| Order book | Best bid and ask, spread, top ten levels, visible quantity and order count when available |
| Trade tape | Sequence number, timestamp, aggressor side, price and filled quantity |
| Latency | p50, p99, p99.9, sample count and measurement window |
| System | CPU, resident memory, queue depth, throughput, rejects and dropped updates |
| Recovery | Last applied sequence, feed health, snapshot age and replica lag |

**Acceptance test.** Pause the dashboard, restart it and verify it can resynchronize. Compare an identical run with the dashboard on and off. A stalled display must never block matching.

## Distributed systems

Start with P45, then P44. Establish a replicated log and a rule for committed entries before enabling automatic failover. Run the first experiments as separate processes on one laptop. Separate hosts are useful later for testing independent failure domains.

- [ ] **P44 · Primary and replica engines** — Assign a single sequence to commands, replicate in that order and give each replica its own engine. Start with a primary and two replicas.  
  **Done when** a restarted replica can load a snapshot, replay the missing suffix and reach the same state as the primary at a common sequence number.

- [ ] **P45 · Deterministic state checksums** — Serialize logical state in canonical symbol, price and FIFO order. Include balances, reservations and pending triggers where implemented. Exclude pointers, padding and wall-clock values.  
  **Done when** equal states produce the same checksum across fresh processes and one altered quantity is detected at a known checkpoint. Compare full states to diagnose a mismatch.

- [ ] **P46 · Automatic failover** — Use the leadership and commit rules from P47–P48. Fence the previous leader, reconnect clients and deduplicate retried requests with persistent client command IDs.  
  **Done when** killing or isolating the leader cannot cause two leaders to commit conflicting commands. Measure outage duration and check every acknowledged command after recovery.

- [ ] **P47 · Raft consensus** — Build a deterministic test harness for terms, voting, append operations, majority commitment and log repair. Persist the state required across restart.  
  **Done when** a minority cannot commit, a stale candidate cannot displace a more up-to-date log, and a healed cluster converges on the same committed prefix.

- [ ] **P48 · Replicated journal** — Extend the local journal with indexed entries, replication progress, a commit position and snapshot transfer. Measure asynchronous replication separately from quorum acknowledgment.  
  **Done when** recovery applies committed commands once and in order. Document which acknowledged writes each durability mode can lose and measure the latency cost.

- [ ] **P49 · Chaos testing** — Inject process kills, network partitions, duplicate delivery, disk-full errors, corrupt snapshots and interrupted writes into disposable test environments.  
  **Done when** each scenario has a replayable seed, a defined expected outcome and a report covering recovery time, acknowledged command loss, duplicate fills and divergence.

- [ ] **P50 · Distributed symbol routing** — Assign each symbol one active owner. Move a hot symbol using a sequence boundary, snapshot, catch-up and a versioned routing table.  
  **Done when** migration preserves FIFO and global live-ID uniqueness, stale routes cannot submit to the old owner, and every accepted command appears once in the final history.

## Benchmark lab

Build a proposed C++20 tool called `ome_lab` on top of the existing Google Benchmark suite, latency histogram and replay utilities. Keep the current CLI tools usable independently. This is an example of the interface to implement.

```sh
./ome_lab --experiment hash-map --orders 10000000 --distribution sequential --seed 42 --repetitions 20
```

### Workload matrix

| Workload | Vary | Watch for |
|---|---|---|
| Current baseline | 14 adds, five cancels and one nine-maker sweep per block | Comparability with existing runs |
| Sequential and random IDs | Key order, load factor and seeded collision-heavy inputs | Probe lengths and cancellation spikes |
| Uniform and Zipfian prices | Number of ticks and concentration around the best price | Cache locality and hot levels |
| Deep queues | Orders at one price, head/middle/tail cancellations | FIFO behavior and unlink cost |
| Cancel-heavy flow | Cancel fraction and live book size | Reuse, fragmentation and index maintenance |
| Liquidity shocks | Sweep depth and size of aggressive orders | Event volume and latency outliers |
| Bursts and idle gaps | Arrival rate, burst duration and inter-burst gaps | Queue buildup and wake-up time |
| Historical replay | Source, time scaling and market regime | Behavior outside synthetic workloads |

### Measurements and review

1. **Check correctness first.** Replay identical inputs through the candidate and reference. Compare events and final state. For a changed matching policy, use a reference that implements that policy.
2. **Separate costs.** Report core processing, queue handoff, socket read to final write, and client round trip separately. Hold batch size, response semantics and journal sync policy fixed when comparing transports.
3. **Measure offered load.** Schedule arrivals independently of completions. Record scheduled send, actual send and response time. Report offered, submitted, completed, rejected, delayed and dropped counts. A bounded sender can fall behind. Measure from the scheduled time as well as the actual send to expose coordinated omission.
4. **Find saturation.** Increase target rate in steps, hold each long enough to reach steady state and allow queues to drain. Record achieved throughput, p50, p99, queue depth and the point where backlog grows continuously. Repeat near that point.
5. **Measure tails honestly.** Report sample counts, p50, p90, p99, p99.9 and maximum. Add p99.99 and p99.999 only with sufficient data. Ten million observations leave about 100 beyond p99.999. A 20,000-request run cannot characterize that tail reliably.
6. **Measure resource use.** Record CPU time, allocations, resident memory and bytes per live order at several depths. With Linux perf or `perf_event_open`, collect cycles, instructions per cycle, L1 and last-level cache misses, branch misses, page faults and context switches where supported. Use sampled profiles and flame graphs to locate expensive functions.
7. **Quantify uncertainty.** Warm up, alternate baseline and candidate runs, repeat 10–20 times and save raw results. Report median, spread and a 95% confidence interval using independent runs. Keep compiler, flags, CPU affinity, dataset and seed with the results.
8. **Review regressions.** Use the existing 5% median slowdown threshold as a review trigger on comparable hardware. Investigate tail latency, variation and memory changes even when the median improves. A slower implementation can still be useful when it adds a documented guarantee.

### Saturation results worksheet

| Offered requests/s | Completed/s | Delayed or dropped | p50 | p99 | p99.9 | Peak queue depth | CPU use |
|---:|---:|---:|---:|---:|---:|---:|---:|
| | | | | | | | |
| | | | | | | | |
| | | | | | | | |
| | | | | | | | |

## Experiment record

Copy this section under each phase you attempt. A well-explained failed prediction is a useful result.

| Field | Your notes |
|---|---|
| Phase, date and commit | |
| Question and prediction | |
| Baseline and single change | |
| Workload, input size and seed | |
| Hardware, OS, compiler and flags | |
| Reproduction command | |
| Correctness checks and failures | |
| Median, tail, throughput and spread | |
| Memory use and hardware counters | |
| What surprised me and why | |
| Decision and trade-offs | |
| Next experiment | |

**Definition of done.** Check off a phase when somebody else can reproduce your test, understand what changed, and see why you kept or rejected the implementation.
