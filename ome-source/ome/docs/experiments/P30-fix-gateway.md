# P30 · FIX session and order entry

**Goal.** Let standard FIX 4.4 clients trade on the engine. The work has three parts: a small documented message set, session recovery across gaps and reconnects, and a guarantee that a resent command can't execute twice. The protocol reference is [docs/protocols/fix.md](../protocols/fix.md).

## Design decisions

**A separate gateway process, not a second listener in `ome_server`.** `ome_fix_gateway` speaks FIX outside and the existing binary protocol to the engine. The engine, its journal and its tests are unchanged, so this lane could run in parallel with the matching-engine phases. The cost is one extra loopback hop per request.

**Four layers, each testable alone.**

| Layer | File | Depends on |
|---|---|---|
| Codec: framing, BodyLength, CheckSum, resync | [fix.hpp](../../include/ome/protocol/fix.hpp) | nothing |
| Session: logon, heartbeats, sequence numbers, resend | [fix_session.hpp](../../include/ome/protocol/fix_session.hpp) | codec, injected clocks |
| Router: D/F/G → requests, events → reports, ClOrdID table | [fix_orders.hpp](../../include/ome/protocol/fix_orders.hpp) | codec, an engine callback |
| Stores: session log, router record log | [fix_store.hpp](../../include/ome/protocol/fix_store.hpp) | filesystem |
| Process: epoll, connections, wiring | [gateway.cpp](../../src/fix/gateway.cpp) | all of the above, `ome::Client` |

The session and router take their clock and engine as parameters. Golden-byte fixtures and the order-mapping tests therefore run without sockets, against a real in-process `MatchingEngine`.

**FIX OrderQty on a replace is the total; the engine's `ModifyOrder.qty` is what remains.** The router keeps CumQty per order and sends `OrderQty − CumQty`, refusing replaces at or below CumQty itself.

**Maker fills reach the maker's session.** The binary protocol returns all of a request's events to the submitting session. The gateway owns every FIX order, so it routes each side of a `Fill` to the session that entered that order.

**Duplicate protection in two places.** The session layer drops a PossDup message whose number was already processed. The router refuses any ClOrdID already used in the session, whether by a filled, cancelled or rejected order. That covers application resends with fresh sequence numbers. The ClOrdID is written to `router.log` before the engine sees the request, so the guarantee holds across a gateway crash.

**Gateway order IDs start at 2^40,** so binary clients that pick small IDs can't collide with them.

## Experiment record

| Field | Notes |
|---|---|
| Phase, date and commit | P30, 2026-12-23, branch `lane-d-protocols` (`b43be4d` … this commit) |
| Question and prediction | How much does FIX cost compared with the fixed 64-byte binary protocol? Predicted: encode and decode 10–30× slower because of text and allocation, and negligible next to a loopback round trip (~20–40 µs). |
| Baseline and single change | Baseline: the binary codec (`encode`/`decode`). Change: the same NewOrder through the FIX codec. One optimisation step, in-place field parsing (`827af58`), measured against its parent. |
| Workload, input size and seed | `ome_fix_bench`: one NewOrderSingle (129 bytes in FIX, 64 in binary), one ExecutionReport (201 bytes), and the gateway path per order over 65,536 distinct ClOrdIDs. Deterministic, no seed. |
| Hardware, OS, compiler and flags | AMD Ryzen AI 9 HX 375, WSL2, GCC 13.3, Release `-O3`. Other lanes were compiling on the same machine, so absolute numbers moved between runs; only alternated comparisons are used. |
| Reproduction command | `ome_fix_bench --benchmark_repetitions=5 --benchmark_report_aggregates_only=true --benchmark_min_time=0.2s`, pinned with `taskset -c 4` for the A/B. |
| Correctness checks and failures | 70 unit tests: codec golden bytes computed independently, every prefix Incomplete, random corrupted streams; session gaps, resend, gap fills, reset, logout, timers; router mapping, duplicates, replace arithmetic, STP, persistence replay. Plus 7 end-to-end tests with real `ome_server` and `ome_fix_gateway` processes: two-session trade, application and PossDup resends, reconnect and resend of a missed fill, one connection per session, gateway restart, garbled input. The whole suite passes. |
| Median, tail, throughput and spread | Unpinned, two runs: binary encode 17–21 ns, decode 18–23 ns; FIX serialize 385–483 ns, build + serialize 0.94–1.1 µs, parse NewOrder 0.79–0.84 µs, parse ExecutionReport 1.17–1.35 µs, gateway path 4.3–4.7 µs. CV 3–8%. In-place parsing, A/B alternated 3× on one core: parse NewOrder 1065–1104 → 643–764 ns, parse ExecutionReport 1601–1800 → 1091–1112 ns, gateway path 6.06–6.56 → 5.87–6.40 µs (within noise). |
| Memory use and hardware counters | Per session: the outbound log in memory (every application message sent, for resend) plus the ClOrdID set. Both grow for the life of the state directory, about 200 bytes per report. Not measured with counters. |
| What surprised me and why | FIX parsing was about 40× slower than binary decode, worse than predicted. Most of it was allocation: one string per field and then a second copy into the Message. Reserving once removed a third of the parse time. The gateway path barely moved, because it is dominated by building reports (one string per field) and formatting SendingTime. |
| Decision and trade-offs | Keep the in-place parser. Keep owning strings in `Message` for now: the gateway path (~5 µs) is still well below the loopback round trip to the engine. A `string_view` message over the receive buffer would cut the remaining allocations, at the cost of tying message lifetime to the buffer. |
| Next experiment | A non-owning `MessageView` for the inbound path and a cached SendingTime (it changes once per millisecond), measured on the gateway path. Then compare a round trip through the gateway against a direct binary round trip using `ome_loadgen`-style traffic. |

## Files

- Protocol reference: [docs/protocols/fix.md](../protocols/fix.md)
- Library: [fix.hpp](../../include/ome/protocol/fix.hpp), [fix_session.hpp](../../include/ome/protocol/fix_session.hpp), [fix_orders.hpp](../../include/ome/protocol/fix_orders.hpp), [fix_store.hpp](../../include/ome/protocol/fix_store.hpp)
- Process: [fix_gateway.hpp](../../include/ome/net/fix_gateway.hpp), [gateway.cpp](../../src/fix/gateway.cpp), [apps/fix_gateway.cpp](../../apps/fix_gateway.cpp)
- Tests: [fix_codec.cpp](../../tests/unit/fix_codec.cpp), [fix_session.cpp](../../tests/unit/fix_session.cpp), [fix_orders.cpp](../../tests/unit/fix_orders.cpp), [fix_store.cpp](../../tests/unit/fix_store.cpp), [fix_gateway.cpp](../../tests/unit/fix_gateway.cpp)
- Benchmark: [bench/fix_codec.cpp](../../bench/fix_codec.cpp)
