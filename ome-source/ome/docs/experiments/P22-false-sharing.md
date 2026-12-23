# P22 · Cache lines and false sharing in the SPSC queue

**Question.** The SPSC queue puts the producer cursor and the consumer cursor on separate 64-byte lines. Is that padding worth 144 extra bytes per queue, and would 128 bytes (out of reach of an adjacent-line prefetcher) be better?

**Answer in one line.** Yes, padding is worth it. With both cursors in one line, streaming throughput drops by roughly half (129 vs 231–259 Mmsg/s) and every ping-pong round trip costs about 50 ns more (256 vs 192–204 ns). Going from 64 to 128 bytes was within noise on this machine, so the default stays at 64.

## What was built

| Piece | File |
|---|---|
| `SpscQueue<T, Layout>` with `spsc_layout::Packed`, `Line64` (default, unchanged) and `Line128`. Only the cursor alignment changes. | [spsc_queue.hpp](../../include/ome/concurrency/spsc_queue.hpp) |
| Object-size static asserts and ordering stress tests typed over all three layouts | [infra_spsc.cpp](../../tests/stress/infra_spsc.cpp) |
| `ome_false_sharing`: memory, streaming throughput, ping-pong handoff latency and a private-counter control | [false_sharing.cpp](../../bench/false_sharing.cpp) |
| Raw output | [p22_false_sharing.txt](../../bench/results/p22_false_sharing.txt) |

Each cursor is the atomic index one side writes, plus that side's cached copy of the other side's index. The cached copy saves a cross-core load whenever the queue is far from full or empty.

| Layout | What shares a line | Object size (u64 payload) |
|---|---|---:|
| `Packed` | mask, slot pointer, both indices, both cached copies (48 B) | 48 B |
| `Line64` | mask and slot pointer in one line; each cursor in its own line | 192 B |
| `Line128` | the same, with 128-byte lines | 384 B |

The slot array (8 KiB at capacity 1,024) is the same for all three, so the padding costs at most 336 bytes per queue. The server uses two queues per shard plus a few shared ones (batch handoff, logger), so the padding comes to well under 1 KiB per shard.

## Experiment record

| Field | Notes |
|---|---|
| Phase, date and commit | P22, 2026-12-23, branch `lane-b-perf`, first commit containing this file |
| Question and prediction | Prediction: packed cursors cost about 2× in throughput (every push and pop invalidates the other core's copy of the line), but only a little in ping-pong latency, because there the line has to move between cores anyway. 128 bytes would help slightly if the prefetcher pulls the neighbouring line. The first part held. Latency suffered more than predicted, and 128 bytes made no measurable difference. |
| Baseline and single change | Baseline: `Line64`, the existing layout. One change: cursor alignment (`Packed`, `Line128`). Algorithm, memory orders, payload (u64), capacity and CPUs are the same for every layout in a run. Every queue object starts on a 128-byte boundary. |
| Workload, input size and seed | Streaming: 20 M sequence numbers per run, producer spins on a full queue, consumer checks order. Ping-pong: 1 M round trips per run after 20 k warm-up, through two queues of the same layout. Control: two threads each doing 20 M relaxed load+store increments of a private counter, 8, 64 or 128 bytes away from the other's. 11 repetitions with the layouts interleaved in each repetition. Deterministic, no seed. |
| Hardware, OS, compiler and flags | AMD Ryzen AI 9 HX 375 (12 cores, 24 vCPUs), WSL2 kernel 6.6.87.2, GCC 13.3, Release `-O3`, no `-march`. Producer on vCPU 2 and consumer on vCPU 4 unless noted. |
| Reproduction command | `build-rel/ome_false_sharing 20000000 11 2 4 1024` (arguments: messages, repetitions, producer CPU, consumer CPU, capacity) |
| Correctness checks and failures | `SpscLayoutTest` (3 layouts × 2 tests: 1 M ordered 16-byte messages; 200 k 96-byte messages through a 2-slot queue) passes in Release and under ThreadSanitizer, as does the full TSan suite. Negative control: changing the producer's `release` store of `write_` to `relaxed` makes TSan report a data race in `pop()` on the first test. The harness exits non-zero on any out-of-order value. |
| Median, tail, throughput and spread | See the tables below: medians of 11 runs, with min–max. |
| Memory use and hardware counters | Object sizes above. Hardware counters (cache misses, HITM) were not collected: `perf` is not available in this WSL2 kernel. |
| What surprised me and why | See findings 2 and 4. |
| Decision and trade-offs | Keep `Line64` as the default. `Line128` doubles the padding with no measurable gain here. It would be worth revisiting on Intel parts, whose spatial prefetcher fetches 128-byte pairs. `Packed` stays only as an experimental layout. |
| Next experiment | Collect HITM / cache-to-cache transfer counts on bare-metal Linux with `perf c2c`, and test whether batching (publishing the index once per N pushes) recovers the packed layout's losses. That changes the algorithm, so it would be a separate phase. |

Caveat: other sessions were compiling on the same host during these runs (load average about 5.5). Hence the wide min–max columns. The medians were stable between a 3-run trial and the 11-run record, and they kept the same order.

## Findings

**1. Streaming throughput: packed cursors halve it.**

| CPUs 2 → 4, Mmsg/s | capacity 1,024: median (min–max) | capacity 64: median (min–max) |
|---|---:|---:|
| packed | 128.5 (115–139) | 93.2 (79–108) |
| line64 | 230.9 (141–290) | 161.7 (107–198) |
| line128 | 259.4 (184–292) | 179.4 (151–197) |

In the packed layout every `push` writes the line that the consumer reads its own index, its cached copy, the mask and the slot pointer from. So every operation on one side invalidates the other side's copy, and the cached copy of the opposite index saves nothing. With padding, each side writes only its own line. It reads the other side's line only when its cached copy says the queue looks full or empty. The smaller queue is slower for every layout because that happens more often, but the gap between layouts stays about the same (1.7–2.0×).

**2. Latency: padding helps even when the line must move anyway.**

| CPUs 2 → 4, capacity 1,024, ns | round-trip p50 (min–max) | p99 | p99.9 | one-way p50 |
|---|---:|---:|---:|---:|
| packed | 256 (236–268) | 1,024 | 14,976 | 128 |
| line64 | 204 (192–214) | 888 | 13,696 | 102 |
| line128 | 192 (192–204) | 864 | 13,568 | 96 |

In ping-pong the queue is almost always empty, so each side must fetch the other's index on every message, whatever the layout. I expected little difference. Packed is still about 50 ns slower per round trip. A likely explanation is that the waiting side spins on the very line the other side is trying to write. Each spin read pulls the line back to shared state, so the writer's store and its subsequent read of the slot data both wait on coherence traffic. With padding the spinner polls a line that only changes once per message. Without `perf c2c` this is a hypothesis. The p99.9 values (13–15 µs) are the same for all layouts: they are WSL scheduling interruptions, not queue behaviour.

**3. The control sizes the raw effect.** Two threads that never read each other's data, 20 M increments each:

| distance | ns/increment, median (min–max) |
|---|---:|
| 8 B (same line) | 1.73 (1.60–1.98) |
| 64 B | 0.53 (0.41–0.60) |
| 128 B | 0.47 (0.36–0.60) |

Sharing a line costs about 3–5× even for independent counters. The penalty is smaller than a full cross-core transfer per increment, because the store buffer lets several stores retire while the line is away. Here, too, 64 and 128 bytes cannot be told apart.

**4. Placement did not change the picture, and that is itself a WSL artefact.**

| capacity 1,024 | vCPUs 2/4 | vCPUs 2/3 ("siblings") | vCPUs 2/16 |
|---|---:|---:|---:|
| packed, Mmsg/s | 128.5 | 114.0 | 99.8 |
| line64, Mmsg/s | 230.9 | 219.8 | 221.5 |
| packed / line64 RTT p50, ns | 256 / 204 | 248 / 194 | 252 / 208 |

Linux reports vCPUs 2 and 3 as SMT siblings sharing an L1. If that were true, false sharing would be nearly free there and the round trip would be well under 100 ns. Instead it matches distant cores. Hyper-V does not promise that guest vCPU pairs map to sibling hardware threads, so the guest topology cannot be trusted for this kind of test. The comparison stays valid because placement is held fixed within each run, but the absolute latencies should not be read as "same core" vs "cross core".

## Limitations

- No hardware counters (`perf` is unavailable in WSL2). The coherence explanations above are inferred from timing, not measured.
- The vCPU topology is virtual (finding 4). The thread placement is fixed but may not match physical cores.
- Concurrent compiles by other sessions add noise. Trust the medians and the ordering of layouts, not single min or max cells.
- The u64 payload makes the cursor traffic as large a share of the cost as possible. Real `Job*` and `Batch*` payloads are also 8 bytes, but the server does much more work per message, so the end-to-end effect there will be smaller.
