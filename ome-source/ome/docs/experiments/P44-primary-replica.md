# P44 · Primary and replica engines

**Goal.** Give every command one sequence number, replicate in that order, and let each replica run its own engine. Start with a primary and two replicas. **Done when** a restarted replica can load a snapshot, replay the missing suffix, and reach the primary's state at a common sequence number. The P45 checksum is the test for "same state".

## Design

**The sequence already exists.** The server's journal holds exactly the commands the engine accepted, numbered 1, 2, 3 … with no gaps. Rejected requests change nothing, so they are never sequenced. Replication is therefore log shipping: deliver journal frames in order and apply them. No new wire format or sequencer is needed. The in-process `replica::Primary` ([replica.hpp](../../include/ome/replica/replica.hpp)) models the same rule for deterministic tests.

**Replica rules** (`replica::Replica`):

| Frame arriving | Result |
|---|---|
| sequence = applied + 1 | Applied to the replica's own engine |
| sequence ≤ applied | `Duplicate`: ignored, even if its content differs. The sequence alone decides, so redelivery is harmless. |
| sequence > applied + 1 | `Gap`: nothing changes; the caller asks for a resend from applied + 1 |
| The replica's engine rejects it | `Divergence` thrown: the primary only sequences accepted commands, so the states already differ |

A replica's engine holds all 16 symbols with 16 shards' worth of capacity, like `ome_replay --journal`. A primary's per-shard capacity limits only ever produce rejects, which are not replicated, so the replica must never run out first. Allocation policies change matching but are not in the journal. The replica reads them from the header of the primary's state log (P45).

**Snapshots and restart.** `save()` writes the server's own snapshot format: `RestingOrder` records, with the offset set to the commands applied. `load()` restores a fresh replica, so catch-up resumes at offset + 1. Because the format is shared, a replica can also bootstrap from the primary's shutdown snapshot.

**`ome_replica JOURNAL DIR [--once] [--snapshot-every N]`** ([replica.cpp](../../apps/replica.cpp)):
- Tails the primary's journal file, reading only complete frames, so a torn tail is never applied.
- Recomputes each checksum the primary recorded in `JOURNAL.state` when it reaches that command. That includes a checkpoint exactly at a restored snapshot. A mismatch stops the replica with the command number.
- Snapshots into `DIR/replica.snapshot` every N commands and on exit, and records the checkpoints it verified in `DIR/replica.state`.
- `--once` catches up to the current end and exits. Without it, the replica follows the journal until SIGINT or SIGTERM.

## Experiment record

| Field | Notes |
|---|---|
| Phase, date and commit | P44, 2026-12-23, branch `lane-f-distributed` (commits `032ee27`..this file) |
| Question and prediction | Can the existing journal be the replication sequence, with each replica running an unmodified engine? Predicted yes: the journal is already contiguous and accepted-only, and P45 can confirm equality without comparing whole books. |
| Baseline and single change | Baseline: P45 (`0e84229`). Change: the `replica` library, the `ome_replica` process, tests and a benchmark. The engine, journal and server are unchanged. |
| Workload, input size and seed | In process: 40,000 random requests over 4 symbols with FIFO, pro-rata and split policies (seed 44), 30,000 over lossy links (seed 4444), 14,000 for the restart (seed 4401). Process level: a 3-shard server with a pro-rata symbol and a checkpoint every 4 records, plus manual runs of 10,000 commands from `ome_loadgen`. |
| Hardware, OS, compiler and flags | AMD Ryzen AI 9 HX 375, WSL2 6.6.87.2, GCC 13.3, Release `-O3`, benchmark pinned to CPU 2, other builds running on the host. |
| Reproduction command | `ctest -R 'replica\|net'`; `ome_bench --benchmark_filter=BM_Replica --benchmark_repetitions=5`; manually: `ome_server 0 3 orders.bin 2:prorata 100`, traffic, then `ome_replica orders.bin replica-a --once` |
| Correctness checks and failures | Primary plus two replicas (one live, one in bursts) agree at every 50th sequence. Over links with 10% and 30% loss, 10–20% duplication and reordering, both replicas recover through bounded resends and match at every checkpoint they reach. A replica killed with 17 unsnapshotted commands restarts at the primary's checksum for its snapshot sequence, then matches the primary at every later checkpoint. Against the server: a replica restarted from its snapshot at command 7 verifies checkpoints 8, 12 and 14 and ends on the primary's checksum. A second replica, starting empty, verifies all four, and both replicas' logs equal the primary's. After one journal quantity is altered, the replica stops at command 8. The lossy-link test also caught a real bug: moving a `Replica` left its engine writing to a destroyed sink. The sink now lives on the heap. Also passes ASan + UBSan. |
| Mutation check | P45's mutations still apply: ranking priority globally breaks the 3-shard-primary versus 1-engine-replica agreement in the server tests. The tampered journal is a mutation of the data path, caught at the next checkpoint. |
| Median, tail, throughput and spread | [p44_replica_restart.txt](../../bench/results/p44_replica_restart.txt). Full replay: 18 / 36 / 94 ms for 10k / 100k / 400k commands. Snapshot load: 15 / 23 / 57 ms for the resulting 3k / 33k / 133k resting orders. |
| Memory use and hardware counters | Each replica engine reserves 1,048,576 order slots (64 MiB of nodes plus index), matching `ome_replay --journal`. No counters: `perf` is unavailable in this WSL2 kernel. |
| What surprised me and why | Snapshots helped less than expected. Both paths pay about 15 ms of first-touch page faults in a fresh million-slot engine, and this workload leaves a third of its commands resting, so the snapshot is not much smaller than the log. The gap grows with history (orders that came and went), which a real day has far more of. |
| Decision and trade-offs | Keep log shipping from the journal file: it needs no server changes, and the journal is already durable and ordered. The replica lags by its poll interval (10 ms when idle). It needs the journal on a shared filesystem, and it trusts journal ordering, with checksums as the check. A TCP replication stream from the pipeline's journal writer would remove the shared-file requirement. That stream is P48 (replicated journal), together with commit positions and quorum acknowledgment. |
| Next experiment | Size the replica engine from the primary's shard count to cut the 15 ms floor. P48: stream frames over TCP with acknowledgments, and measure asynchronous replication against quorum acknowledgment. |

## Files

- Library: [replica.hpp](../../include/ome/replica/replica.hpp)
- Process: [replica.cpp](../../apps/replica.cpp)
- Tests: [replica.cpp](../../tests/unit/replica.cpp), [net_state.cpp](../../tests/unit/net_state.cpp)
- Benchmark: [replica.cpp](../../bench/replica.cpp)
