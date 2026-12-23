# P41 · Market data reconstruction

**Goal.** Build an independent subscriber that rebuilds the order book from public market data alone.

**Done when** the subscriber matches the engine's visible depth at checkpoints and explicitly marks its book stale after a sequence gap.

This phase covers **aggregate depth** (quantity per price). Order-level reconstruction depends on the ITCH-style feed from P31, which another lane is building.

## Pieces

| Piece | File | Role |
|---|---|---|
| Feed | [feed.hpp](../../include/ome/recon/feed.hpp) | Turns engine events into public `LevelUpdate` and `Trade` messages with one feed-wide sequence number |
| Depth | [depth.hpp](../../include/ome/recon/depth.hpp) | A plain price → quantity book; `visible_depth(engine)` is the truth to compare with |
| Subscriber | [subscriber.hpp](../../include/ome/recon/subscriber.hpp) | Applies the feed, detects gaps and inconsistencies, buffers, recovers from snapshots |
| Channel | [channel.hpp](../../include/ome/recon/channel.hpp) | A seeded faulty link: drop, duplicate, delay, corrupt |
| Tool | [recon.cpp](../../apps/recon.cpp) | `ome_recon`: runs a P38 scenario end to end and reports |

## Rules

| Situation | Subscriber behaviour |
|---|---|
| Next expected sequence number | Apply it, then apply any buffered messages that now follow on |
| Sequence number already seen | Ignore it and count it as a duplicate |
| Sequence number past a gap | Buffer it (at most 4,096) and mark the book **Stale** |
| Late message fills the gap | Drain the buffer; the book is **Live** again without a snapshot |
| Buffer full | Drop the message and remember it was lost: only a snapshot newer than it can help |
| Update's stated best price or best total disagrees with the book | Integrity failure: **Stale** until a snapshot |
| Snapshot at sequence S | Replace the book, discard buffered messages ≤ S, replay the rest |

Live means: no corruption, nothing lost, nothing buffered, and every sequence number seen so far applied.

## Design decisions

**What is public.** Only level totals and trades. There are no order IDs, accounts, accepts, rejects, cancels or modifies: their effect on the book already arrives as a level update. An iceberg's hidden reserve never appears, because the engine's `BookUpdate` counts only the visible slice. A test checks this.

**Absolute totals, not deltas.** Each `LevelUpdate` states the level's new total rather than a change. A duplicate applied twice would therefore be harmless, though the subscriber still drops duplicates. Any error in a level is overwritten the next time that level changes. The cost: a corrupted total on a level that never changes again stays wrong.

**A redundant check for free.** The engine's `BookUpdate` already carries the side's best price and total after the change, so the feed passes them through. After every update the subscriber compares its own best with them. That catches corruption *with no sequence gap*, which sequence numbers alone can't see.

**Snapshots are taken between requests.** `snapshot_of(publisher, engine)` pairs the publisher's sequence number with `visible_depth(engine)`. This is only valid at a request boundary, when every message for that engine state has been published. In a real system, the snapshot service would read the book on the matching thread between batches.

**The truth is independent.** `visible_depth()` reads the engine's resting orders and adds up each order's shown quantity. It doesn't use the feed or the engine's level totals, so a publisher bug that dropped or doubled an update would show up as a mismatch.

## Verification

- **Exactness:** every P38 preset, 30,000 requests, perfect link. The subscriber stays live and equals `visible_depth(engine)` at every checkpoint. Its trade volume equals the engine's fills.
- **Done-when property:** over a link that drops, duplicates and reorders, a subscriber that is live and caught up always matches the engine exactly, for every preset. Gaps, duplicates and recoveries all occur during the run.
- **Unit cases:** reordering heals without a snapshot; duplicates are ignored; a lost message keeps the book stale until a snapshot; overflow needs a snapshot newer than the dropped message; buffered messages after a snapshot are replayed on top of it; invalid symbols and self-contradicting updates are integrity failures.
- Release and ASan+UBSan test suites pass.

## Experiment 1: how long to wait before asking for a snapshot

**Question.** A gap may be a reordered message that will arrive shortly, or a lost one that never will. Asking for a snapshot at once is simple but expensive. Waiting saves snapshots but leaves the book stale for longer. Where is the balance?

**Prediction.** Delays are at most 8 messages, about 5 requests. Waiting less than that should trigger many unnecessary snapshots for gaps that would heal themselves. Waiting longer should cost stale time and save almost nothing.

**Setup.** `ome_recon calm 200000 --drop 1000 --dup 5000 --delay 20000 --wait W`: calm preset, 4 symbols, seed 42, about 320,000 feed messages. The link drops 0.1%, duplicates 0.5% and delays 2% by 1–8 messages. Raw output is in [p41_recovery_wait.txt](../../bench/results/p41_recovery_wait.txt).

| Wait (requests) | Snapshots | Stale time |
|---:|---:|---:|
| 0 | 4,541 | 0%* |
| 1 | 3,636 | 2.2% |
| 2 | 2,810 | 4.0% |
| 4 | 1,456 | 6.3% |
| 8 | 365 | 7.9% |
| 16 | 328 | 9.1% |
| 64 | 304 | 15.8% |
| 256 | 230 | 34.2% |

\*The simulation applies a snapshot instantly. In reality, fetching one takes time, so wait 0 isn't actually free.

**Result.**
- The prediction held. At wait 0, the subscriber took 4,541 snapshots for about 320 real losses, 14× too many. (The tool doesn't print the drop count with the summary I saved; a drops-only run at the same rate saw 315 drops and needed exactly 315 snapshots at wait 0.) By wait 8 it was down to 365, close to the real number. Past that, stale time grows roughly linearly and almost no snapshots are saved.
- The best setting is just above the link's worst reordering, so measure the reordering first.
- Snapshot counts keep falling slowly at very long waits for an unhelpful reason. While the subscriber waits, more drops land inside the same stale period, and one snapshot covers several of them.
- The book was **never wrong** while live and caught up: zero mismatches across all 12 runs.

## Experiment 2: what the best-price check can and can't catch

`ome_recon wide 100000 --corrupt 5000` corrupts 0.5% of level updates on the deep-book preset:
- The best-price check caught 462 of 652 corrupted updates (71%).
- The other 190 changed a level below the best. Those stay wrong until their level changes again, and in a 1,870-level book that can take a long time.
- The full book was wrong at 8,356 of 12,500 "live" checkpoints. **The top of book was never wrong**, and a test asserts it.

So the redundant best fields protect what most consumers read (top of book), but not full depth. Options that would close the gap, none implemented here:
- a checksum over the whole side in every message (CPU cost on the publisher);
- periodic snapshots on a separate channel;
- per-message CRCs, as real UDP feeds have. These catch corruption on the wire, though not publisher bugs.

## What I'd do next

- Order-level reconstruction on top of P31's ITCH-style feed, checked against `engine.snapshot()` order by order.
- A real UDP transport (P29) with a TCP snapshot service, and measured rather than simulated delays.
- A periodic checksum message and a measurement of its effect on publishing cost.
