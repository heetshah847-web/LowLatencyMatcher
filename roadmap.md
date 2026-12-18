# Roadmap: Low-Latency Order Matching Engine (parallel lanes)

All work is modern C++ (C++20) built with CMake: engine, network server,
client, load generator, benchmarks and tools. No other languages, no
scripts, no web UI.

The roadmap is split into **4 lanes** that can run side by side. Each phase
belongs to one lane, lists the phases it depends on, and touches only its
own folder. That way 2–3 phases can be in progress at once without stepping
on each other.

---

## The lanes

| Lane | Owns folder | What it builds |
|---|---|---|
| **E — Engine** | `include/ome/core/`, `src/core/` | order book, matching, lifecycle, optimizations |
| **V — Verify & Measure** | `tests/fuzz/`, `tests/reference/`, `bench/` | reference model, fuzzing, invariants, latency harness |
| **I — Infrastructure** | `include/ome/memory/`, `include/ome/concurrency/`, `include/ome/persist/` | object pool, hash map, SPSC queue, journal, logging |
| **N — Network** | `include/ome/protocol/`, `include/ome/net/`, `apps/` | binary protocol, TCP server, client, load generator |

Lane I's building blocks are **generic** (they know nothing about orders),
so that lane can start almost immediately.

---

## Dependency map

```
            P0 Matching core ✅
             │
   ┌─────────┼──────────────────────────────┐
   │         ▼                              ▼
   │   P1 Contracts (short gate)      P4 Building blocks (I)
   │         │                              │
   │  ┌──────┼───────────┐                  │
   │  ▼      ▼           ▼                  │
   │ P2 Life-  P3 Reference  P5 Protocol     │
   │ cycle (E) + fuzz (V)    codec (N)       │
   │  │                       │             │
   │  ├────────► P6 Bench     │             │
   │  │          harness (V)  │             │
   │  │           │           ▼             │
   │  │           │     P8 TCP server,      │
   │  │           │     client, loadgen (N) │
   │  ▼           ▼           │             │
   │ P7 Optimize core (E) ◄───┼─────────────┤
   │  │                       │             │
   │  │     P9 Journal, replay, logging (I) ◄┘ (needs P2, P4, P5)
   │  │           │           │
   │  ▼           ▼           ▼
   │ P10 Threaded pipeline + sharding (E + I + N)
   │           │
   │           ▼
   └──────► P11 Integration, recovery, CI
```

| Phase | Lane | Depends on | Size |
|---|---|---|---|
| P0 Matching core ✅ | E | – | M |
| P1 Contracts | E | P0 | S |
| P2 Order lifecycle & events | E | P1 | M |
| P3 Reference model & fuzzing | V | P1 | M |
| P4 Building blocks | I | P0 | M |
| P5 Protocol codec | N | P1 | S |
| P6 Benchmark harness | V | P2 | M |
| P7 Optimize core | E | P2, P4, P6 (P3 as safety net) | L |
| P8 TCP server, client, load generator | N | P2, P5 | L |
| P9 Journal, replay, logging | I | P2, P4, P5 | M |
| P10 Threaded pipeline & sharding | E/I/N | P4, P7, P8 | L |
| P11 Integration, recovery, CI | all | everything | M |

---

## Suggested waves (2–3 phases at once)

| Wave | Run in parallel | Why this grouping |
|---|---|---|
| 1 | **P1** + **P4** | P1 is short and unlocks three lanes; P4 needs nothing but P0 |
| 2 | **P2** + **P3** + **P5** (P4 finishing) | all only need the frozen contracts |
| 3 | **P6** + **P8** + **P9** | P2 has landed; benchmarking, networking and persistence don't overlap |
| 4 | **P7** (+ P8 / P9 finishing) | optimization needs the harness numbers from P6 |
| 5 | **P10** | joins engine, queues and network |
| 6 | **P11** | final integration |

If you only want two lanes at a time, pair **E + I** first, then **V + N**.

---

## Rules that make parallel work safe

1. **Contracts are frozen after P1.** Changing a shared header in
   `include/ome/contracts/` is its own short serial step; all lanes rebase
   after it.
2. **One lane, one folder.** A phase only edits its lane's folders plus
   adding its target to the top-level `CMakeLists.txt`.
3. **One CMake library and test target per lane** (`ome_core`, `ome_infra`,
   `ome_net`, `ome_verify`), so a lane builds and tests on its own.
4. **One git branch per phase**, merged only when that phase's *Done when*
   list is green under ASan + UBSan (TSan too for anything threaded).
5. **Integrate through interfaces, not internals.** Lanes N and V talk to
   the engine only through the P1 contracts.

---

## Reviewing and benchmarking with Google's C++ tools (all phases)

Google's open-source C++ tools are used throughout to test, benchmark and
review the engine. All are C++, all are pulled in through CMake.

| Tool | Repo | Used for | From phase |
|---|---|---|---|
| **GoogleTest** | `github.com/google/googletest` | unit, invariant and stress tests | P0 ✅ |
| **Google Benchmark** | `github.com/google/benchmark` | micro-benchmarks and latency comparisons | P4, P6, P7 |
| **Google C++ Style Guide** + `clang-format` / `clang-tidy` `google-*` checks | `google.github.io/styleguide/cppguide.html` | code review rules, enforced automatically | P1 onward |
| **Sanitizers** (ASan, UBSan, TSan, originally from Google) | built into GCC/Clang | memory, undefined-behaviour and data-race review | P0 ✅ |
| **libFuzzer** | built into Clang | fuzzing the book and protocol decoder | P3, P5 |

### Adding Google Benchmark (do this at the start of P4)

```cmake
option(OME_BUILD_BENCH "Build benchmarks" ON)
if(OME_BUILD_BENCH)
  find_package(benchmark QUIET)
  if(NOT benchmark_FOUND)
    include(FetchContent)
    FetchContent_Declare(
      googlebenchmark
      GIT_REPOSITORY https://github.com/google/benchmark.git
      GIT_TAG        v1.10.0   # pin a release tag
    )
    set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
    set(BENCHMARK_ENABLE_GTEST_TESTS OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googlebenchmark)
  endif()
  add_executable(ome_bench bench/order_book_bench.cpp)
  target_link_libraries(ome_bench PRIVATE ome benchmark::benchmark_main)
endif()
```

A first benchmark looks like this:

```cpp
#include <benchmark/benchmark.h>
#include "ome/order_book.hpp"

static void BM_AddRestingOrder(benchmark::State& state) {
  ome::OrderBook book{1};
  std::vector<ome::Trade> trades;
  ome::OrderId id = 0;
  for (auto _ : state) {
    // alternate prices so orders rest without matching
    book.add({++id, 1, ome::Side::Buy, ome::OrderType::Limit,
              ome::TimeInForce::GTC, 1000 - static_cast<ome::Price>(id % 100), 10},
             trades);
    benchmark::DoNotOptimize(book);
  }
}
BENCHMARK(BM_AddRestingOrder);
```

### Benchmark suite to build up

| Benchmark | Measures | Phase |
|---|---|---|
| `BM_AddRestingOrder` | insert into a level, no match | P4/P6 |
| `BM_CancelOrder` | id lookup + O(1) unlink | P6 |
| `BM_MatchSingleLevel` | aggressive order fills at one price | P6 |
| `BM_SweepLevels/N` | market order walks N levels (`->Range(1, 64)`) | P6 |
| `BM_MixedFlow` | 70% add / 25% cancel / 5% aggressive | P6 |
| `BM_Pool_vs_New`, `BM_FlatMap_vs_Unordered` | P4 parts vs `std::` | P4 |
| `BM_SpscThroughput` | queue ops/sec across two pinned threads (`->Threads(2)`) | P4 |

### How to run and compare (the review loop)

```bash
cmake -S . -B build-rel -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS="-O3 -march=native"
cmake --build build-rel -j
./build-rel/ome_bench --benchmark_repetitions=10 \
    --benchmark_report_aggregates_only=true \
    --benchmark_out=bench/results/p6_baseline.json --benchmark_out_format=json
```

- Save a **baseline JSON per phase** in `bench/results/`.
- After each optimization (P7 especially), rerun and compare against the
  baseline. Google Benchmark ships a `compare.py` tool for this; to stay
  C++-only, the P6 harness includes a small C++ `ome_bench_compare` that
  reads two JSON files and prints the % change per benchmark.
- Look at the median and the spread (`stddev`, `cv`) across repetitions,
  not one number. Reject a change that is faster on average but noisier.
- Pair with the P6 latency histogram (p50/p99/p99.9). Google Benchmark
  reports averages per iteration; the histogram shows the tail.

### Code review checklist (Google style)

- `.clang-format` with `BasedOnStyle: Google`; `.clang-tidy` enabling
  `google-*`, `bugprone-*`, `performance-*`, `modernize-*`,
  `cppcoreguidelines-*` (tuned for hot-path exceptions).
- Every merge: format clean, tidy clean, tests green under ASan+UBSan
  (TSan for threaded code), and no benchmark regression over ~5% versus the
  saved baseline.

---

## P0: Matching core ✅ (Lane E)

- Integer prices in ticks (`std::int64_t`), never `double`.
- `PriceLevel`: intrusive doubly linked FIFO, O(1) push, pop and remove.
- `OrderBook`: bids `std::map<Price, PriceLevel, std::greater<>>`, asks
  `std::map<Price, PriceLevel>`, `std::unordered_map<OrderId, Order>` for
  O(1) cancel.
- Price-time priority; trades at the resting price. Limit (GTC), Market,
  IOC, FOK, Cancel. `MatchingEngine` routes per symbol.

**Done when:** 25 unit tests pass under sanitizers. ✅

---

## P1: Contracts (Lane E, short gate)

Goal: freeze the shared vocabulary so other lanes can start.

- Move shared types into `include/ome/contracts/`: ids, `Price`, `Side`,
  `OrderType`, `TimeInForce`, request structs (`NewOrder`, `CancelOrder`,
  `ModifyOrder`), event structs (`Accepted`, `Rejected`, `Fill`,
  `Cancelled`, `Modified`, `BookUpdate`).
- An `EventSink` **C++20 concept**: anything with `on(const Fill&)`, etc.
  The book is a template on the sink, so there's no virtual call cost.
- A recording sink for tests (`std::vector<Event>` with `std::variant`).
- Restructure folders into the lane layout and per-lane CMake targets.

**Done when:** all P0 tests still pass on the new layout; headers compile
on their own.

**C++:** `concept`/`requires`, `std::variant`, strong typedefs.

---

## P2: Order lifecycle & events (Lane E)

- **Modify**: reduce size keeps priority; price change or size increase
  loses it.
- Global order-id uniqueness across symbols (`id → symbol` index).
- **Self-trade prevention** per account (cancel-newest / cancel-oldest).
- The book emits events through the sink instead of returning results;
  L1 and L2 `BookUpdate` events.

**Done when:** every state change emits exactly one event; tests assert on
event sequences.

**C++:** templates on concepts, `std::span`, `[[nodiscard]]`.

---

## P3: Reference model & fuzzing (Lane V)

- A slow, obviously correct **reference book** (`std::vector`, linear scans).
- **Invariant checker**: book never crossed after matching, level totals
  equal order sums, FIFO by `seq`, id index matches levels.
- **Differential fuzzing** with libFuzzer (`-fsanitize=fuzzer`) and a
  seeded `std::mt19937_64` generator: same input to both books, compare
  every event. Starts with P0/P1 operations; add modify/STP once P2 lands.
- Binary order-stream files + deterministic **replay** tool.

**Done when:** millions of random operations, zero mismatches, sanitizers on.

**C++:** `<random>`, binary I/O, `std::bit_cast`, `static_assert` on layout.

---

## P4: Building blocks (Lane I)

Generic, order-agnostic components, each with its own tests and
micro-benchmarks:

- **Object pool**: pre-allocated storage + intrusive free list, O(1)
  `acquire`/`release`, no heap use after startup.
- **Open-addressing hash map**: linear probing, power-of-two capacity,
  tombstone-free deletion (backward shift).
- **SPSC ring buffer**: power-of-two capacity, `std::atomic` head/tail on
  separate cache lines, acquire/release ordering, cached opposite index.
- Thread utilities: core pinning (`pthread_setaffinity_np`), `_mm_pause` spin.

**Done when:** unit tests pass; SPSC passes TSan stress test; each beats its
`std::` counterpart in a Google Benchmark micro-benchmark.

**C++:** placement new, `std::atomic` and the memory model,
`alignas(std::hardware_destructive_interference_size)`, `std::jthread`.

---

## P5: Protocol codec (Lane N)

- Fixed-size, little-endian binary messages with a header
  (`length`, `type`, `seq`): `Login`, `NewOrder`, `Cancel`, `Modify`,
  `ExecReport`, `Trade`, `Reject`, `Heartbeat`.
- Encode/decode with `std::memcpy`/`std::bit_cast` over
  `std::span<std::byte>`; never cast raw pointers.
- Maps 1:1 onto the P1 contract structs.
- **Fuzz the decoder**: garbage input must never crash or over-read.

**Done when:** round-trip tests for every message; decoder fuzzed clean.

**C++:** `std::endian`, `std::span<std::byte>`, `static_assert(sizeof)`.

---

## P6: Benchmark harness (Lane V)

- Google Benchmark micro-benchmarks (see the Google tools section): add, cancel,
  match one level, sweep N levels, mixed flow. Save a JSON baseline.
- Latency harness with a realistic flow (e.g. 70% add, 25% cancel,
  5% aggressive); per-op timing with `__rdtscp()` calibrated against
  `std::chrono::steady_clock`.
- Log-linear **histogram** in C++: p50, p90, p99, p99.9, max, throughput.
- Pinned core, warm-up, Release `-O3 -march=native`; results saved as text
  in `bench/results/` for comparison across phases.

**Done when:** one command prints a stable table (p50 within ~5% run to run).

**C++:** intrinsics, `benchmark::DoNotOptimize`, reading `perf stat`.

---

## P7: Optimize core (Lane E)

Uses P4 parts, measured by P6, checked by P3.

- `Order` storage from the **object pool**; id lookup through the
  **open-addressing map**.
- Replace `std::map` levels with a **flat array indexed by tick** over a
  price band plus a best-price cursor (try a sorted `std::vector` too).
- Reusable event buffers; hot fields first; `static_assert(sizeof(Order))`.

**Done when:** zero hot-path allocations (counting `operator new` in a test),
P3 fuzzing still clean, p99 clearly better than the P6 baseline, and
Google Benchmark comparison shows no regressed benchmark.

**C++:** cache-friendly layout, `[[likely]]`, branch reduction, `std::pmr`.

---

## P8: TCP server, client, load generator (Lane N)

- Non-blocking POSIX sockets + `epoll`, `TCP_NODELAY`, RAII socket wrappers,
  buffers that handle partial reads and writes.
- Sessions: login, heartbeats, sequence gaps, optional cancel-on-disconnect.
- At first, calls the engine directly on the I/O thread (single-threaded);
  P10 moves matching to its own thread.
- `ome_client` library and `ome_loadgen` that replays P3 order files at a
  target rate and reports round-trip p50/p99.

**Done when:** load generator sustains a target rate; malformed or abrupt
clients never crash the server.

**C++:** RAII over file descriptors, `epoll`, move-only types.

---

## P9: Journal, replay, logging (Lane I)

- **Journal**: append each accepted input (P5 wire format) to a binary log
  with periodic flush; **replay** rebuilds the book exactly.
- **Snapshots** of book state for faster recovery.
- **Async logger**: records pushed through the P4 SPSC queue, formatted on a
  background thread with `std::format`.

**Done when:** replaying a journal produces the same events as the live run.

**C++:** `std::filesystem`, `std::format`, crash-safe writes,
`std::source_location`.

---

## P10: Threaded pipeline & sharding (Lanes E + I + N)

- Gateway thread (P8) → SPSC → matching thread(s) (P7) → SPSC → publisher
  and journal threads (P9).
- **Symbol sharding**: N matching threads, each pinned to a core and owning
  a set of symbols; busy-spin input loops.
- End-to-end latency measured from socket read to response write.

**Done when:** TSan clean under load; end-to-end p99 reported with P6 harness.

**C++:** `std::jthread` + `std::stop_token`, false-sharing avoidance.

---

## P11: Integration, recovery, CI (all lanes)

- Kill-and-restart test: server rebuilt from journal/snapshot matches exactly.
- CI (GitHub Actions) on GCC and Clang: tests under ASan, UBSan, TSan, plus a
  short fuzz run.
- `clang-format` / `clang-tidy` configs; final README with ASCII architecture
  diagram and a benchmark table across phases.

**Done when:** CI green on every push; recovery test passes.

---

## Target layout

```
include/ome/
  contracts/    shared types, requests, events, EventSink concept   (P1)
  core/         order book, matching engine                         (E)
  memory/       object_pool, flat_hash_map                          (I)
  concurrency/  spsc_queue, thread_utils                            (I)
  persist/      journal, snapshot, logger                           (I)
  protocol/     messages, codec                                     (N)
  net/          tcp_server, connection, client                      (N)
src/            implementations, same sub-folders
apps/           ome_server, ome_client, ome_loadgen, ome_replay     (N)
bench/          micro-benchmarks, latency harness, results/         (V)
tests/          unit/, reference/, fuzz/, stress/                   (V + each lane)
```
