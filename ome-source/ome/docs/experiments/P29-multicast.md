# P29 · UDP multicast market data

**Question.** Can the engine's book changes go out as one sequenced UDP feed to many subscribers? Can every subscriber detect drops, duplicates and reordering, then resynchronize to exactly the publisher's state? What does that cost in publishing time, latency and recovery time?

**Answer in one line.** Yes. Every subscriber in every test and run converged to the publisher's book digest at every checkpoint, including under seeded 5% drop, 10% duplication, reordering past the window, a 5,000-request outage and a late join. The real cost is not encoding (about 150–175 ns per message, mostly the `std::map` level book) but the loopback socket. At about 100k packets/s per receiver the kernel's 208 KiB receive buffer starts dropping packets, and the TCP recovery path then carries the feed.

## What was built

| Piece | File |
|---|---|
| Packet format: 16-byte header (version, flags, count, session, first sequence), length-prefixed `LevelUpdate` / `Trade` messages, heartbeats, snapshot flags; golden byte tests | [packet.hpp](../../include/ome/md/packet.hpp), [md_packet.cpp](../../tests/unit/md_packet.cpp) |
| `Publisher`: an `EventSink`, so a `MatchingEngine<Publisher>` publishes directly; MTU batching, heartbeats, a level book for snapshots, and a ring of recent messages for retransmission | [publisher.hpp](../../include/ome/md/publisher.hpp), [book.hpp](../../include/ome/md/book.hpp) |
| `Subscriber`: gap, duplicate and late-packet detection, `stale()` flag, bounded reorder buffer, retransmit-then-snapshot recovery through a transport-agnostic `RecoverySource` | [subscriber.hpp](../../include/ome/md/subscriber.hpp), [md_feed.cpp](../../tests/unit/md_feed.cpp) |
| `LossyChannel`: seeded drop / duplicate / delay, used in tests and as `--drop/--dup/--reorder` in both apps | [lossy.hpp](../../include/ome/md/lossy.hpp), [md_faults.cpp](../../tests/unit/md_faults.cpp) |
| Recovery request format and TCP service (`RecoveryServer`, `TcpRecovery`) | [recovery.hpp](../../include/ome/md/recovery.hpp), [net.hpp](../../include/ome/md/net.hpp), [net.cpp](../../src/md/net.cpp) |
| UDP multicast sender/receiver (`IP_MULTICAST_LOOP`, TTL 0, `SO_REUSEADDR` group bind) with unicast fan-out as fallback | same, [md_net.cpp](../../tests/unit/md_net.cpp) |
| End-to-end test: engine → multicast → three faulty subscribers → TCP recovery, eight checkpoints | [md_integration.cpp](../../tests/unit/md_integration.cpp) |
| `ome_md_publisher`, `ome_md_subscriber` | [md_publisher.cpp](../../apps/md_publisher.cpp), [md_subscriber.cpp](../../apps/md_subscriber.cpp) |
| `ome_md_bench` and raw output | [md_bench.cpp](../../bench/md_bench.cpp), [p29_md.txt](../../bench/results/p29_md.txt), [p29_apps.txt](../../bench/results/p29_apps.txt) |

## Protocol

```text
header  u8 version=1 | u8 flags (1 snapshot, 2 last snapshot) | u16 count | u32 session | u64 seq
message u16 length | u8 type | fields, little endian, no padding
  type 1 LevelUpdate  symbol u32, side u8, price i64, total u64      (24 bytes)
  type 2 Trade        symbol u32, price i64, qty u32, maker u64, taker u64 (35 bytes)
```

- **Sequence per message.** As in MoldUDP64, the header carries the first sequence and the count. A gap is therefore known to the message, not just the packet.
- **Level updates are absolute.** A `LevelUpdate` carries the level's total visible quantity, taken from the engine's `BookUpdate`. Applying one twice is harmless, and a snapshot is simply every non-empty level. Order-by-order (L3) data is P31's job.
- **Heartbeats** are empty packets carrying the next sequence. The publisher sends one every 100 ms, so a subscriber that lost the *tail* of a burst still notices.
- **Unknown message types** are skipped by length and counted. A bad version, unknown flags, a count that disagrees with the bytes, an out-of-range enum and trailing bytes all reject the packet.
- **Recovery is out of band** over TCP. A 16-byte request (retransmit `from, count` or snapshot) is answered with `[u32 length][packet]` frames in the same packet format, then a zero length. A snapshot's header sequence is the last message it covers.

**Subscriber state machine.** In-order messages apply at once. A message ahead of the expected sequence waits in a bounded map (4,096 messages). A packet that arrives late but fills an open gap counts as *reordered*. One whose messages were all seen counts as a *duplicate*. If the gap is still open after 8 more packets, or the buffer overflows, or the caller polls, the subscriber asks for a retransmit of exactly the missing range. If the history (65,536 messages by default) no longer holds that range, or the subscriber has never synced, it loads a snapshot, drops buffered messages the snapshot already covers and applies the rest. `stale()` is true from the first sign of a gap until it closes.

## Experiment record

| Field | Notes |
|---|---|
| Phase, date and commit | P29, 2026-12-23, branch `lane-i-mcast`, first commit containing this file |
| Question and prediction | Prediction: (1) encoding would cost well under 50 ns per message, since it is a memcpy into a buffer; (2) loopback multicast would deliver everything below ~200k packets/s; (3) recovery time would be dominated by the TCP round trip. (1) and (2) were wrong, (3) holds only for small gaps (see below). |
| Baseline and single change | Baseline: the same `MatchingEngine` with a sink that only counts events. Change: the `Publisher` as the sink (flush per request, then per 16 requests). For the network: one receiver against two, and offered packet rate. |
| Workload, input size and seed | `bench::BookFlow` seed 42: 60% resting limits within 40 ticks of 1000, 28% cancels, 12% modifies, 4% market orders, four symbols. 200,000 requests → 271,214 messages (1.36 per request) in 165,483 packets (59 bytes average) with flush per request. The book stands at ~245 levels. Tests use seeds 1–3 and 29; faults are seeded per subscriber. |
| Hardware, OS, compiler and flags | AMD Ryzen AI 9 HX 375 (24 logical CPUs), WSL2 kernel 6.6.87.2, GCC 13.3, `CMAKE_BUILD_TYPE=Release` (`-O3`). `net.core.rmem_max = wmem_max = 212,992`, so the 4 MiB socket buffers the code requests are capped at 208 KiB. **The host was shared**: other lanes were building and running servers, with a load average of 34–35 during the benchmark runs. |
| Reproduction command | `build/ome_md_bench 200000 5`. For the app run, see [p29_apps.txt](../../bench/results/p29_apps.txt). |
| Correctness checks and failures | `ctest`: `md` (packet, feed and fault suites, 24 tests) and `md_net` (TCP, UDP and integration, 9 tests). Both pass in Release and under ASan + UBSan. In the seeded fault test, six subscribers × three seeds × 30 checkpoints all match the publisher's book, which itself must equal the engine's resting orders aggregated per level. Failures found while building it: a lost final packet went unnoticed without a heartbeat (fixed: heartbeats carry the next sequence, and tests assert it), and a duplicate of a buffered packet was miscounted as reordered (fixed: classification by whether the packet contributed new messages). |
| Median, tail, throughput and spread | See the tables below. Two runs are in the raw file. Microbenchmarks moved by ±10% between runs, network percentiles by up to 2×. |
| Memory use and hardware counters | Publisher history: 65,536 × 40-byte `std::variant` = 2.5 MiB by default. Reorder buffer: at most 4,096 map nodes per subscriber. Level book: one `std::map` node per level (~250 here). Hardware counters were not collected: `perf` is not usable in this WSL2 kernel. |
| What surprised me and why | See findings 1 and 3. |
| Decision and trade-offs | Keep the design: per-message sequence numbers, absolute level updates, TCP recovery, retransmit before snapshot. Flush per request by default (lower latency). `--batch 16` cuts packets 13× for ~10% less publisher cost. |
| Next experiment | Replace the publisher's and subscriber's `std::map` with the engine's tick-array levels. Move recovery off the receive thread so a retransmit does not stall the socket. Measure on a native Linux host with `rmem_max` raised, and across a physical NIC. |

## Results

**1. Encoding is cheap, keeping the book is not.** Medians of five runs, 200,000 requests:

| | run 1 | run 2 |
|---|---:|---:|
| engine alone, ns/request | 159.5 | 148.2 |
| engine + publisher, flush every request | 384.2 | 379.5 |
| engine + publisher, flush every 16 requests | 369.5 | 335.5 |
| publisher overhead, ns/message (flush 1) | 165.6 | 170.6 |
| subscriber decode + apply, ns/message | 101.8 | 105.1 |

A quiet earlier run on the same build measured 92 ns per request for the engine alone and 177 ns per message for the publisher, so the load inflated the engine more than the publisher. The overhead is mostly `LevelBook::apply`: a `std::map` find-or-insert, with a node allocation each time a level appears and a free each time it empties. The rest is the `std::function` send and copying a 40-byte variant into the history ring. Packing the bytes themselves is a few stores. Batching 16 requests per packet removes 92% of packets but only ~10% of the cost, because the per-message work stays.

**2. Loopback multicast, publish-to-apply latency** (run 2; *rx i/n* = receiver *i* of *n*; *recover* = messages fetched over TCP):

| offered pkt/s | rx | achieved pkt/s | send ns/pkt | first-hand delivery | p50 µs | p99 µs | recover |
|---:|:--:|---:|---:|---:|---:|---:|---:|
| 50,000 | 1/1 | 50,000 | — | 100.00% | 24.8 | 1,344 | 0 |
| 50,000 | 2/2 | 49,936 | — | 100.00% | 28.4 | 2,785 | 0 |
| 100,000 | 1/1 | 100,001 | — | 99.78% | 20.0 | 1,393 | 407 |
| 100,000 | 2/2 | 92,915 | — | 96.88% | 29.7 | 3,899 | 5,181 |
| 200,000 | 1/1 | 199,829 | 5,004 | 82.33% | 266 | 5,112 | 47,597 |
| unpaced | 1/1 | 247,685 | 4,037 | 85.68% | 55 | 5,898 | 38,859 |
| unpaced | 2/2 | 142,345 | 7,025 | 78.83% | 201 | 6,554 | 57,517 |

In the unpaced rows, *send ns/pkt* is the real cost of one `sendto`: about 4 µs with one receiver and 7 µs with two. On loopback the kernel delivers into every member socket synchronously, so a multicast send costs more as subscribers are added. Over a NIC it would cost the same for any number of subscribers. Every packet lost first-hand was recovered: the "recover" column counts messages that came back over TCP afterwards.

**3. The tail is recovery, not the network.** The p50 stays at 20–30 µs until the receive buffer overflows. The p99 is milliseconds even at 50k packets/s because the subscriber recovers on its receive thread: while one TCP retransmit is in flight, datagrams queue, and when the 208 KiB buffer fills, the kernel drops more. The app run shows the same thing: a subscriber with 5% injected loss received only 45,793 of 165,602 packets first-hand. It recovered 197,783 messages over TCP and still ended on the publisher's digest. The fault-free subscriber in the integration test also saw real gaps whenever it stalled. Loss amplifies itself unless recovery runs off the receive path.

**4. Recovery time over loopback TCP** (median of 21, connect included):

| case | run 1 ms | run 2 ms | messages/s |
|---|---:|---:|---:|
| retransmit 100 messages | 0.22 | 0.27 | ~0.4 M |
| retransmit 1,000 | 0.79 | 0.61 | ~1.5 M |
| retransmit 10,000 | 2.69 | 3.08 | ~3.5 M |
| retransmit 100,000 (2 requests) | 32.9 | 27.0 | ~3.4 M |
| snapshot 250 levels | 0.45 | 0.42 | — |
| snapshot 2,000 levels | 1.40 | 1.23 | — |
| snapshot 16,000 levels | 6.05 | 5.65 | — |

Small gaps cost the connect plus one round trip (~0.2 ms). Past ~10,000 messages, recovery is throughput-bound at ~3.5 M messages/s, roughly the publisher's own encoding rate. At this workload's ~245 levels a snapshot (0.4 ms) is cheaper than retransmitting more than ~1,000 messages. The subscriber still tries a retransmit first, because a snapshot loses the trades in the gap. A size-aware policy is a possible refinement.

**5. Four separate processes** ([p29_apps.txt](../../bench/results/p29_apps.txt)): `ome_md_publisher --requests 200000 --rate 50000` plus three `ome_md_subscriber` processes (no faults; 5% drop + 2% dup + 5% reorder; and one that joined 2 s late through a snapshot) all printed `digest=931c5dbac394c5fb`, the same as the publisher's, with 271,214 messages. The publisher reached 48k requests/s in its first seconds. Over the whole run it averaged ~22k/s: it shared CPUs with the busy host and answered 2,690 recovery requests under the same lock.

## Limitations

- **Multicast works in WSL2 on loopback.** Group join on 127.0.0.1, `IP_MULTICAST_LOOP` and TTL 0 deliver to every local member. The integration test still probes first and falls back to unicast fan-out, which the code supports, if a host cannot. No physical network was measured.
- **Snapshots do not carry trades.** A subscriber that recovers by snapshot has the correct book but misses the trades in the gap, and its trade count is short. Retransmits do carry trades.
- **Publisher restarts** change the session id. The subscriber ignores packets from other sessions; joining a new session requires a new `Subscriber`.
- **Recovery runs on the receive thread**, which causes finding 3. Snapshot consistency relies on the publisher lock: the recovery thread sees the book at a message boundary.
- WSL2 scheduling and the shared host make the network percentiles indicative only. The deterministic tests are the proof of correctness; the timings describe this machine on this day.
