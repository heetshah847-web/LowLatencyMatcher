# P47 · Raft consensus

**Goal.** Build a Raft core that a deterministic harness can test: terms, voting, AppendEntries, majority commitment and log repair, with the state that must survive a restart kept in durable storage. **Done when** a minority cannot commit, a stale candidate cannot displace a more up-to-date log, and a healed cluster converges on the same committed prefix.

## Pieces

| File | What it is |
|---|---|
| [raft/log.hpp](../../include/ome/raft/log.hpp) | 1-based log with a term-0 sentinel at index 0, the consistency check (`matches`), the election restriction (`up_to_date`) and `first_of_term` for fast repair. `PersistentState` = term, vote, log. |
| [raft/storage.hpp](../../include/ome/raft/storage.hpp) | `Storage` interface (`save_vote`, `save_log(first, entries)`, `load`) and `MemoryStorage`, which the harness owns so it outlives a simulated crash. |
| [raft/file_storage.hpp](../../include/ome/raft/file_storage.hpp) | Checksummed whole-state file. Each save writes `<path>.tmp`, fsyncs it, renames it over the file and fsyncs the directory. |
| [raft/node.hpp](../../include/ome/raft/node.hpp) | One participant as a pure, single-threaded state machine: `tick()`, `receive()`, `propose()`, `take_messages()`, `take_committed()`. No clock, no threads, no I/O apart from `Storage`. Election timeouts come from a seeded splitmix64. |
| [raft/sim.hpp](../../include/ome/raft/sim.hpp) | `Cluster`: a logical clock plus a network with per-message delay, loss, duplication, random delivery order, partitions, and crash/restart. Everything derives from one seed. |
| [raft/checker.hpp](../../include/ome/raft/checker.hpp) | `SafetyChecker`, attached to a cluster and run after every step. |
| [apps/raft_sim.cpp](../../apps/raft_sim.cpp) | `ome_raft_sim [seeds] [ticks]`, which produces the measurements below. |

## Rules as implemented

| Situation | Behaviour |
|---|---|
| Any message with a higher term | Adopt the term, clear the vote, become follower. The term and vote are persisted **before** any reply is queued. |
| RequestVote | Granted only if the term is current, no other vote was cast this term, and the candidate's log is at least as up to date (higher last term, or same last term and at least as long). Duplicate requests from the same candidate are granted again, so replies can be retried safely. |
| AppendEntries consistency | Rejected unless the log has `prev_index` with `prev_term`. The reply hint is either one past the follower's end or the first index of the conflicting term. The leader moves `next` to `max(match+1, hint)` and ignores hints at or above `next`, which are stale. |
| Conflict truncation | Entries already present with the same term are skipped. The log is cut only at the first real term conflict, so a delayed, shorter AppendEntries can never delete newer entries (`DelayedShortAppendDoesNotTruncate`). |
| Leader commit | The leader sorts the match indexes and takes the quorum-th largest. It commits that index **only if the entry is from its own term** (Raft §5.4.2, figure 8). |
| New leader | Appends an empty no-op so entries from earlier terms can commit without waiting for a client (§8). The state machine skips empty commands. |
| Follower commit | `max(commit, min(leader_commit, prev_index + entries))`: commit never runs past the prefix this request proved, and never moves back. |
| Restart | Term, vote and log come from storage. Commit and apply positions start at 0 and are relearned, and committed entries are handed to the state machine again from index 1. |

### Checked after every simulated step

- **Election safety:** at most one leader per term, across every node ever seen.
- **Log matching:** for every pair of live nodes, the highest index where the terms agree must have identical prefixes.
- **Leader completeness:** a leader of term T holds every committed entry that some node already saw committed in a term below T. The checker records the smallest term in which each commit was observed, so this check can miss a violation but never reports a false one.
- **State-machine safety:** no two nodes apply different entries at the same index. Applies must also arrive in order.
- No live node's commit index moves backwards or past its log, and an entry stays the same once committed.

## "Done when" scenarios

[scenarios.cpp](../../tests/raft/scenarios.cpp) attaches the checker to every step.

| Test | What it shows |
|---|---|
| `MinorityCannotCommit` | 5 nodes. The leader and one follower are cut off and the leader takes 10 proposals. The pair replicates them to each other but commit stays at its old value for 400 ticks. The other three elect a leader in a higher term and commit. After healing, every stranded entry is gone from every log. |
| `StaleCandidateCannotDisplaceUpToDateLog` | 3 nodes. One node is isolated while 10 entries commit, and its term climbs past the others' through repeated timeouts. The leader is then killed and the network healed. The stale node's higher term forces the up-to-date node to a higher term, but the stale node never becomes leader: the up-to-date node wins, and no committed entry is lost. |
| `HealedClusterConvergesOnCommittedPrefix` | 5 nodes, 10% loss, 5% duplication, rolling partitions and crashes for 3000 ticks. Then healing: every node ends with an identical log and commit index, and every entry committed before healing is unchanged. |
| `WholeClusterRestartKeepsCommittedEntries`, `LeaderCrashFailsOverAndRepairsLog` | Every node restarts from storage, and an old leader's uncommitted tail gets repaired. |
| `RaftFile.ClusterRestartsFromDiskAndKeepsCommittedEntries` | The same done-when check, but with `FileStorage`: a lossy run with a crash, then every process "stops", and a fresh cluster opened on the same files has identical persistent state and keeps every committed entry. |
| `RaftEngine.ReplicasBuildIdenticalBooksThroughFaults` | Log entries are 64-byte encoded `NewOrder`/`CancelOrder` frames. Each of the 5 nodes applies committed entries to its own `MatchingEngine`. Under loss, a crash and a partition, every replica ends with the same `snapshot()` and fill count as an engine fed the committed sequence directly. |

## Experiment record

| Field | Notes |
|---|---|
| Phase, date and commit | P47, 2026-12-23, branch `lane-j-raft` (the measurement app is commit `2c68209`). |
| Question and prediction | How do elections, commit latency and message cost behave as message loss rises? **Prediction:** at 0% loss, commit takes about 2 network trips (≈4 ticks with a 1–3 tick delay), and more nodes mean proportionally more messages (≈2× from 3 to 5). Loss should hurt elections first: a lost vote reply wastes a whole 10–20 tick timeout, while a lost append is retried at the next heartbeat (3 ticks). I expected msgs/commit to *rise* with loss because of retransmissions. |
| Baseline and single change | Baseline: 0% loss. Single variable: per-message drop probability of 1, 5, 10, 20 or 30%, for 3- and 5-node clusters. |
| Workload, input size and seed | Each run: elect a leader, then 2000 ticks with one 8-byte command every 2 ticks sent to the current leader, then crash the leader and keep proposing until a new command commits. 200 seeds per row (seed = s·1000 + n). Election timeout 10–20 ticks, heartbeat 3, delay 1–3, batch 64, no duplication. The checker runs on every 10th tick and once at the end. |
| Hardware, OS, compiler and flags | AMD Ryzen AI 9 HX 375 (24 logical CPUs), WSL2 kernel 6.6.87.2, g++ 13.3.0, Release `-O3`. The simulation is single-threaded and its results are logical ticks, so hardware affects only how long the run takes (33 s for all 12 rows). |
| Reproduction command | `cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build --target ome_raft_sim && build/ome_raft_sim 200 2000`. Raw output: [p47_raft_sim.txt](../../bench/results/p47_raft_sim.txt). Every number is the same on every rerun. |
| Correctness checks and failures | All 12 configurations: 0 safety violations over 2400 runs. Fuzz: 5000 random seeds with 0 failures (44 s in Release). Each seed picks 3 or 5 nodes, delays up to 10, up to 30% loss, up to 20% duplication, heartbeat 1–4 and batch 1–16, plus random crashes, restarts, partitions and proposals to random (including stale) leaders for 2000 ticks; after healing it must converge and commit a new entry. ctest runs 300 seeds. The full suite passes in Release and in ASan+UBSan. Mutation tests are in the table below. |
| Median, tail, throughput and spread | See the results table below. |
| Memory use and hardware counters | Not measured; nothing here is a hot path. `FileStorage` rewrites the whole state on every save (2 fsyncs per save), so its cost grows with log length. That's acceptable for tests and would not be for production. |
| What surprised me and why | (1) **Messages per commit *fell* as loss rose** (3 nodes: 7.63 → 5.39). `sent` counts what nodes produce, and every lost request also removes the reply it would have caused, and the immediate catch-up send that reply would have triggered. Retransmission rides on the heartbeat, which runs anyway, so loss reduces traffic instead of adding it. (2) **Commit latency barely moved:** p50 went from 4 to 5 ticks at 30% loss. Each proposal re-sends all unacknowledged entries, and heartbeats every 3 ticks carry them too, so a lost append costs at most about one heartbeat. (3) **Failover p99 grew far more than election p99** (3 nodes: 84 → 314 ticks). After a crash, candidates must also win RequestVote under loss, and split votes repeat whole timeouts. (4) Random fuzzing **did not catch** mutation M1 below (commit by count alone, ignoring term). The leader's no-op leaves an old-term entry alone on a majority only for a very narrow window, so only the targeted unit test exposes it. |
| Decision and trade-offs | Keep: the pure node plus a seeded simulator made every failure replayable from one number, and both mutations the fuzz found arrived with a seed to rerun. Keep the leader no-op, since it bounds failover. Rejected for now: pre-vote and check-quorum. Without them a partitioned node rejoins with an inflated term and forces an election, which `StaleCandidateCannotDisplaceUpToDateLog` shows is safe but disruptive. Rejected for production: whole-file `FileStorage`. Log compaction and snapshots are not implemented. |
| Next experiment | Add pre-vote and measure how many disruptive elections it removes after a heal. Pipeline AppendEntries (advance `next` optimistically) and compare msgs/commit. Replace the whole-file store with an append-only log file plus a small replaced term/vote file, and measure fsyncs per commit. P48 can reuse the commit rule and the checker. |

### Results (200 seeds per row, times in ticks)

| Nodes | Loss | First leader p50 / p99 | Terms to first leader (mean) | Commit p50 / p90 / p99 | Msgs per commit | Proposals lost | Failover p50 / p99 |
|---|---|---|---|---|---|---|---|
| 3 | 0% | 16 / 35 | 1.07 | 4 / 5 / 6 | 7.63 | 0.00% | 23 / 84 |
| 3 | 1% | 16 / 35 | 1.07 | 4 / 5 / 6 | 7.57 | 0.00% | 24 / 71 |
| 3 | 5% | 16 / 39 | 1.10 | 4 / 5 / 6 | 7.31 | 0.00% | 24 / 71 |
| 3 | 10% | 16 / 39 | 1.14 | 4 / 5 / 6 | 6.95 | 0.00% | 25 / 85 |
| 3 | 20% | 17 / 50 | 1.29 | 4 / 6 / 7 | 6.19 | 0.00% | 34 / 139 |
| 3 | 30% | 17 / 74 | 1.47 | 5 / 7 / 10 | 5.39 | 0.04% | 47 / 314 |
| 5 | 0% | 15 / 29 | 1.06 | 4 / 5 / 6 | 15.26 | 0.00% | 22 / 48 |
| 5 | 1% | 15 / 29 | 1.07 | 4 / 5 / 6 | 15.14 | 0.00% | 22 / 48 |
| 5 | 5% | 15 / 31 | 1.09 | 4 / 5 / 6 | 14.62 | 0.00% | 23 / 71 |
| 5 | 10% | 16 / 39 | 1.22 | 5 / 5 / 6 | 13.91 | 0.00% | 24 / 77 |
| 5 | 20% | 16 / 52 | 1.40 | 5 / 6 / 7 | 12.39 | 0.01% | 31 / 108 |
| 5 | 30% | 18 / 72 | 1.71 | 5 / 7 / 9 | 10.86 | 0.06% | 47 / 208 |

"Commit" is measured from the tick the leader accepts a proposal to the tick that same leader's commit index covers it with the same term. "Proposals lost" are proposals a later leader overwrote before they committed: a client would have to retry them, and their absence is safe. Failover runs from crashing the leader to the first new command committed by a successor. The prediction held for latency (4 ticks) and for the roughly 2× message cost from 3 to 5 nodes (7.63 vs 15.26). It failed on the direction of message cost under loss.

### Mutation tests

Each bug was introduced on its own into `node.hpp`, then the scenario, checker and fuzz tests (2000 seeds) were run.

| Mutation | Caught by |
|---|---|
| M1: commit the quorum index regardless of its term | Only `RaftCommit.OldTermEntriesNeedACurrentTermEntryAbove` (unit). Fuzz and scenarios missed it; see surprise (4). |
| M2: follower commit capped by its log end instead of the verified prefix | `RaftChecker.ChaoticClusterStaysSafe` and fuzz seed 18. |
| M3: truncate at `prev_index + 1` on every AppendEntries | 5 tests, including `MinorityCannotCommit` and the fuzz. |
| M4: grant a vote even after voting for someone else this term | Fuzz seed 3 ("nodes 0 and 1 both lead term 63"), plus the stale-candidate and healing scenarios. |
| Election restriction disabled (`up_to_date` always true) | Fuzz (leader completeness), `StaleCandidateCannotDisplaceUpToDateLog`, `HealedClusterConverges` and the log unit test. |
