# P45 · Deterministic state checksums

**Goal.** Reduce the logical state of every book to one 64-bit number. Two processes that would behave identically from now on must produce the same number, and any difference must change it. Replicas (P44), failover (P46) and chaos tests (P49) all need this check: "are we in the same state at sequence N?"

## What counts as state

| Included | Excluded, and why |
|---|---|
| Every resting order: symbol, side, price, id, account, visible slice, hidden iceberg reserve, peak, self-trade policy | Order type and time in force: every resting order is a GTC limit |
| Each order's **priority**: its rank among all resting orders of its symbol, both sides, 0 = earliest | The engine's sequence counter. Only relative order matters, and restoring a snapshot renumbers it |
| Each symbol's trading phase (P15) and allocation policy (P14) | Level totals and best prices: they are sums of the visible slices |
| | Pointers, pool slots, hash-table layout, padding, capacity, wall-clock time, shard assignment |

Priority covers both sides because an auction uncross (P15) reports the earlier of the two crossing orders as the maker. Two books with the same orders entered in a different side order behave differently, so they must hash differently (test `PriorityAcrossSidesIsStateBecauseUncrossUsesIt`).

Balances, reservations and pending stop triggers are not implemented yet (P13, P16, P18). Each of those phases should add its state to `symbol_checksums()` and bump `kStateFormat`.

## Design

**Canonical form** ([state_digest.hpp](../../include/ome/core/state_digest.hpp)). `canonical()` takes `snapshot()` (priority-acquisition order), assigns per-symbol ranks, then sorts by symbol, side (buy first), price (best first) and priority. Within a price level, priority order *is* FIFO order. The input is just a list of `RestingOrder` plus per-symbol settings, so the same code serves:
- the optimized and the tree engine (through `snapshot()`, `phase()` and `allocation()`, with no change to `matching_engine.hpp`);
- the independent reference model (its `snapshot()` is already in arrival order);
- a multi-shard server (shard snapshots concatenated: a symbol lives on one shard, so per-symbol order survives).

Because ranks are per symbol, the checksum does not depend on the shard count. A 3-shard server's checkpoints verify against a one-engine replay of its journal.

**Encoding and hash.** Each field is written as fixed-width little-endian bytes, whatever the host, into 64-bit FNV-1a. Each symbol gets its own digest: format tag, symbol, phase, allocation, order count, then its orders. The total is FNV-1a over the format tag and the 16 symbol digests, so a mismatch can be narrowed to a symbol cheaply. Each FNV step is a bijection of the hash state, so equal-length inputs that differ in a single byte always hash differently. Other differences collide with probability about 2⁻⁶⁴. The hash is not cryptographic: it catches bugs and corruption, not a forger.

**Diagnosis.** `describe()` prints the canonical state as text, and `first_difference()` names the first setting or order that differs, for example `symbol 2: order 0: expected sell 500 #0 id=6 … shown=7 …, got … shown=8 …`.

**Checkpoint log** ([state_log.hpp](../../include/ome/persist/state_log.hpp)). The server writes `orders.bin.state`:

```text
ome-state 1 allocation=2:prorata
4 1d1606193ef32c31
8 48bde01f88c720b9
```

The header stores the allocation policies because they change matching but are not in the journal. A verifier needs them to replay, and a restart with different policies is refused instead of quietly diverging. Each line is `JOURNAL_RECORDS CHECKSUM`. The server writes one line at every clean checkpoint (SIGINT/SIGTERM). With `ome_server … [allocation] N`, it also writes one after the first batch that ends at or past each multiple of N records. A line is synced on write. A torn last line is cut on reopen, like the journal's partial tail.

**Verification.**
- *On startup:* recovery recomputes every recorded checkpoint at or after the snapshot as it replays past it. A mismatch, a log ahead of the journal, or changed policies stop startup with the journal record named.
- *Offline:* `ome_replay --verify orders.bin.state orders.bin` replays the journal in one engine and checks every line. `ome_replay --state N FILE [ALLOCATION]` prints the canonical state after N requests, so two copies can be compared with `diff`.
- *Across fresh processes:* `ome_replay --checksum EVERY FILE [ALLOCATION]` prints a log for any request stream. The `state_checksum` CTest runs it twice in separate processes and compares both outputs with [a golden log](../../tests/golden/p45_flow_seed42.state). The golden log pins the encoding across builds and hosts.

## Experiment record

| Field | Notes |
|---|---|
| Phase, date and commit | P45, 2026-12-23, branch `lane-f-distributed` (11 commits from `9afa617`) |
| Question and prediction | Can one 64-bit value prove that two engines are in the same logical state, with no engine changes, at a cost small enough for periodic checkpoints? Predicted: yes for correctness; cost dominated by hashing at about 1 ns per byte. |
| Baseline and single change | Baseline: `9028cae` (P15 engine call phase). Change: a canonical serializer and hash beside the engine, a checkpoint log in the server pipeline, and replay verification. Matching code is unchanged. |
| Workload, input size and seed | Correctness: scripted books, 20,000 + 5,000 random differential requests (seeds `0x45`, `0xc0ffee`), 20,000 for field alteration (seed 4545), a seeded `--generate` flow (20,000, seed 42). Cost: N resting orders over 4 symbols, 1 in 8 icebergs, N = 1,024, 16,384 and 65,536. |
| Hardware, OS, compiler and flags | AMD Ryzen AI 9 HX 375, WSL2 6.6.87.2, GCC 13.3, Release `-O3`, benchmark pinned to CPU 2. Five other builds were running on the host during the runs. |
| Reproduction command | `ctest -R 'core\|verify\|infra\|net\|state_checksum'`; `ome_bench --benchmark_filter=BM_State --benchmark_repetitions=5` |
| Correctness checks and failures | 16 unit tests ([state_digest.cpp](../../tests/unit/state_digest.cpp)). Reference model, optimized engine and tree engine agree at every 64th random request under FIFO, pro-rata and split, and a snapshot-restored engine agrees too. Altering any one of five fields of a random resting order is detected and located, over 200+ trials. Golden log from two fresh processes. Server end to end ([net_state.cpp](../../tests/unit/net_state.cpp)): a 3-shard server's checkpoints equal an in-process engine's. After one journal quantity is raised (record 6), `--verify` and a snapshot-less restart both fail at record 8, the next checkpoint. Also passes ASan + UBSan. |
| Mutation check | Leaving the hidden reserve out of the hash: caught by `HiddenIcebergReserveIsState` and the differential alteration test. Ranking priority globally instead of per symbol: caught by 3 unit tests and 2 server tests, because sharded and single-engine states no longer agree. |
| Median, tail, throughput and spread | Medians from [p45_state_digest.txt](../../bench/results/p45_state_digest.txt). FNV-1a alone: 50 ns per order at 1k and 16k, 55 ns at 64k. `snapshot()`: 13 µs / 1.4 ms / 9.1 ms. Full checksum: 0.14 ms / 5.7 ms / 20–40 ms at 1k / 16k / 64k. The 64k figure doubled between two runs; the parallel builds make it noisy. |
| Memory use and hardware counters | A checkpoint allocates the snapshot (24 B per order) plus the canonical vector (48 B per order): about 4.5 MiB at 64k orders, released afterwards. No counters: `perf` is unavailable in this WSL2 kernel. |
| What surprised me and why | Hashing was not the cost. The two sorts are: `snapshot()` sorts by sequence and `canonical()` re-sorts by price. At depth, cache misses walking 64k scattered pool nodes and sorting them cost 6–10× the hash. My prediction was wrong. |
| Decision and trade-offs | Keep, as an off-by-default periodic checkpoint plus one at shutdown. The gateway pauses all shards while it checksums, about 20 ms for a full 64k book, so keep N in the tens of thousands of records. A visitor inside the engine could emit levels in canonical order and drop both sorts. It was rejected for now to keep `matching_engine.hpp` free of P45 changes while Lane A is editing it. |
| Next experiment | P44: replicas compare checksums at common sequence numbers. Then try an engine-side canonical visitor and measure how much of the 20 ms it removes. |

## Files

- Canonical state and hash: [state_digest.hpp](../../include/ome/core/state_digest.hpp)
- Checkpoint log and allocation spec: [state_log.hpp](../../include/ome/persist/state_log.hpp)
- Server: [pipeline.hpp](../../src/net/pipeline.hpp) (`checksum()`, recording, recovery verification), [server.hpp](../../include/ome/net/server.hpp), [server.cpp](../../apps/server.cpp)
- Tools: [replay.cpp](../../apps/replay.cpp) (`--checksum`, `--verify`, `--state`)
- Tests: [state_digest.cpp](../../tests/unit/state_digest.cpp), [state_digest_verify.cpp](../../tests/reference/state_digest_verify.cpp), [state_log.cpp](../../tests/unit/state_log.cpp), [net_state.cpp](../../tests/unit/net_state.cpp), [state_checksum.cmake](../../tests/scripts/state_checksum.cmake)
- Benchmark: [state_digest.cpp](../../bench/state_digest.cpp)
