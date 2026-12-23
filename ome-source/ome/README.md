# OME · C++20 order matching engine

OME matches integer-tick orders by price and arrival time. Run it in process, replay a binary stream, or connect to the local TCP server. The repository includes a tree-based baseline, an optimized book, an independent reference model, benchmarks, fuzz targets and recovery tests.

## Build and run

Use Linux with CMake 3.22+, a C++20 standard library with `std::format`, and GCC 14 or Clang 19. CMake looks for installed GoogleTest and Google Benchmark packages first. Otherwise it fetches hash-pinned releases 1.16.0 and 1.10.0. For an offline application build, pass `-DBUILD_TESTING=OFF -DOME_BUILD_BENCH=OFF`.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j2
ctest --test-dir build --output-on-failure
build/ome_server 9000 2 orders.bin
```

The server prints its port when it is ready. In a second terminal, run `build/ome_client 9000` and enter these commands on an empty book.

```text
sell 101 1 995 3 7
buy 102 1 1000 5 8
modify 102 1 999 1 8
cancel 102 1 8
ping
quit
```

The buy fills three units at the maker's price of 995. Two units rest at 1000. The modification moves the remaining bid to 999 and reduces it to one unit, then the cancel removes it. Use Ctrl+C in the server terminal to checkpoint the empty book.

| Program | Arguments and behavior |
|---|---|
| `ome_server [port] [shards] [journal] [allocation]` | Defaults to 9000, one shard and `orders.bin`. Port 0 requests an ephemeral port. `allocation` such as `2:prorata,3:split40` sets per-symbol matching policies (default FIFO); keep it unchanged across restarts. |
| `ome_client [port]` | Reads one command per line. Buy and sell use `id symbol price qty account [gtc\|ioc\|fok] [show=PEAK]`, where `show` makes an iceberg. A price of zero means market. Modify uses the same fields without time in force. Cancel takes `id symbol account`. |
| `ome_replay --generate FILE COUNT [SEED]` | Writes reproducible 70/25/5 traffic on four symbols. The default seed is 42. |
| `ome_replay FILE [EVENTS]` | Runs requests through one engine and optionally writes every event in binary form. |
| `ome_replay --journal FILE [EVENTS]` | Validates a closed server journal's sequence numbers and rejects inconsistent records. Allows up to 16 shards' worth of live orders. |
| `ome_loadgen FILE [rate] [port]` | Replays at a target rate in requests/s, with up to 256 outstanding requests. Reports achieved rate, rejects and round-trip percentiles. |
| `ome_md_publisher [--feed HOST:PORT]... [--recovery PORT] [--requests N] [--rate R]` | Runs an engine over a generated (or `--input`) stream and publishes its book changes as a sequenced UDP multicast feed, default 239.255.29.1:29001, with a TCP snapshot/retransmit service on port 29002. `--batch`, `--drop`, `--dup` and `--reorder` set packet batching and injected faults. `--help` lists all options. |
| `ome_md_subscriber [--feed HOST:PORT] [--recovery HOST:PORT]` | Rebuilds the level book from the feed, recovers missed packets, and prints health and top of book each second, then a final sequence and book digest. |

Generate a workload on a fresh book. Keep the stream, journal and event output in separate files. The generator and event writer truncate their output.

```sh
build/ome_replay --generate flow.bin 20000 42
build/ome_replay flow.bin expected.bin
build/ome_loadgen flow.bin 10000 9000
```

After stopping a server started with an empty journal and used only for this workload, run `build/ome_replay --journal orders.bin actual.bin`. The output should be byte-identical to `expected.bin`.

## In-process API

```cpp
#include "ome/order_book.hpp"

int main() {
  ome::RecordingSink sink;
  sink.events.reserve(64);
  ome::MatchingEngine engine(sink, 4096);
  ome::OrderBook book(1, engine);
  book.process(ome::NewOrder{1, 1, ome::Side::Buy, ome::OrderType::Limit,
                             ome::TimeInForce::GTC, 1000, 10, 42});
  engine.process(ome::CancelOrder{1, 1, 42});
  return engine.valid() && engine.size() == 0 ? 0 : 1;
}
```

A bound `OrderBook` checks the symbol before submitting to its engine. All views on the same engine share one live-ID index. The engine also accepts a span of requests. Use one writer per engine. The sink must outlive the engine and handle events synchronously without throwing or reentering the engine. A recording sink owns its event vector. Clear it between requests and reserve for the maximum sweep, or consume events directly in a custom sink.

- Symbols are 1–16. Prices are signed 64-bit ticks in the inclusive range 1–65,535 for limits. Quantities are positive 32-bit integers. Level totals are 64-bit. IDs and accounts use integer aliases with fixed widths. ID 0 is reserved. Account 0 is valid.
- IDs may be reused after a terminal fill or cancellation. The default limit is 65,536 resting orders per engine or shard. A full book rejects all new orders, including aggressive orders. Cancels and modifications remain available.
- By default FIFO applies within a price. A symbol can instead share each price level pro-rata, or split it between a FIFO part and a pro-rata part; see the [P14 notes](docs/experiments/P14-allocation-policies.md). Trades execute at the resting price. GTC limits rest any residual. Market and IOC orders cancel their residual. FOK checks the entire eligible path before mutation.
- An iceberg is a GTC limit with `display` set to its peak. It trades its full size when aggressive, then shows at most one peak while resting. Level totals and book updates count only the visible slice. When a slice is filled the next one joins the back of the queue and loses time priority. Cancels release the whole residual. FOK counts hidden quantity and follows the same refresh order. An iceberg may refresh at most 1,024 times; market, IOC and FOK icebergs are invalid. See the [P12 notes](docs/experiments/P12-iceberg-orders.md).
- Modify specifies **new remaining quantity**. For an iceberg it is the new total, and a same-price reduction cuts hidden quantity before the visible slice. A same-price reduction or unchanged size retains priority. Increasing quantity or changing price removes the order and rematches with a fresh timestamp. Cancels and modifications must match the account and symbol.
- The incoming order selects `Stp::None`, `CancelNewest` or `CancelOldest`. The selected policy causes matching accounts to cancel the taker or maker as selected. A failed FOK leaves all makers intact. The interactive client defaults to no prevention. The library exposes the full policy.
- A successful submission starts with `Accepted`, `Modified` or `Cancelled`. Every execution emits one `Fill` naming both orders. Each level mutation emits a `BookUpdate` with changed price and size plus the same side's best price and size. Zero denotes an empty level or side. A failed request emits one `Rejected`.

## Execution and recovery

```text
TCP client  <----  nonblocking epoll gateway  ---->  session / live-ID index
                            |
                   SPSC per symbol shard
                     /      |      \
                 book 0   book 1   ... book N-1
                     \      |      /
                     ordered SPSC results
                            |
                    journal writer --> append + sync
                            |
                       publisher --> encoded responses --> gateway
```

The gateway dispatches up to 64 frames from one read. Symbol modulo shard count selects a pinned matching thread. A possible ID conflict across shards splits the batch so earlier fills and cancels take effect first. Workers spin for up to 512 idle polls, then sleep for 10 µs between polls to leave CPU time for I/O. The gateway waits for ordered journal and publication completion before starting the next batch. The logger uses its own bounded SPSC queue. A slow diagnostic destination can drop records.

The optimized engine stores intrusive FIFO nodes in a fixed pool and indexes IDs with a backward-shift hash table. A multiplicative hash spreads sequential IDs. Each side has a tick array and a cached best rank. A three-level bitmap skips gaps. Only active slots need initialization. The tree baseline uses the same matching rules with ordered levels and an unordered ID index. `valid()` checks crossing, FIFO links, sequence order, live IDs and level totals. `snapshot()` returns resting orders in priority-acquisition order, each with its visible quantity, and `restore()` re-inserts such a record without matching. An iceberg's hidden reserve lives in a side array indexed by pool slot, so the order node stays at 64 bytes.

The binary journal contains accepted state commands, including disconnect cancels, with contiguous sequence numbers. The server holds an exclusive writer lock and syncs each batch before replies. SIGINT and SIGTERM publish a checksummed snapshot by atomic rename. Startup loads that snapshot then replays the journal suffix. Snapshots store `RestingOrder` records so a partly filled iceberg slice restores exactly; snapshots written before icebergs, which hold `NewOrder` records, still load. A partial last frame is truncated. Invalid snapshots or inconsistent complete records stop startup. To replay from zero, preserve a copy of the files and start with a copy of the journal under a fresh name. Keep the same shard count for consistent capacity limits.

**Operational boundaries** — The server binds to IPv4 loopback. It assumes trusted clients. Login negotiates cancellation on disconnect and does not authenticate accounts. Responses go to the requesting connection. Clients supply account IDs. Session state does not survive crashes. A crash between sync and reply can leave a committed order without a client acknowledgment. The journal has no request deduplication across sessions or automatic rotation. Use this project for local engineering and measurement.

## Market data feed

`ome::md::Publisher` is an event sink, so `MatchingEngine<md::Publisher>` publishes each `BookUpdate` as an absolute level update and each `Fill` as a trade. Packets carry a session, the first message's sequence number and a count; empty heartbeats carry the next sequence. `md::Subscriber` detects gaps, duplicates and late packets, marks itself stale and buffers early messages (bounded). It then recovers over TCP: first a retransmit from the publisher's history, otherwise a snapshot followed by the buffered messages. Snapshots rebuild the book but not the trades inside the gap. See the [P29 notes](docs/experiments/P29-multicast.md) for the byte layout, fault tests and measurements.

```sh
build/ome_md_subscriber &                       # joins 239.255.29.1:29001
build/ome_md_subscriber --drop 0.05 --seed 7 &  # with injected loss
build/ome_md_publisher --requests 200000 --rate 50000 --linger 3
```

Each process ends with a `FINAL` line; converged subscribers print the publisher's `digest`. For unicast, pass `--feed 127.0.0.1:PORT` to the subscriber and one `--feed` per subscriber to the publisher. Multicast uses TTL 0 and loopback, so the feed stays on the host.

## Wire format

Every frame occupies 64 bytes, little endian. Bytes 0–1 hold length 64, 2–3 hold the type, 4–11 hold the sequence, then fields follow in declaration order without alignment padding. Unused bytes must be zero. IDs are u64, prices i64, symbols/accounts/quantities u32, level totals u64 and enums/flags u8. See [contract types](include/ome/contracts/types.hpp) and the [codec](include/ome/protocol/codec.hpp).

| Type | Payload |
|---|---|
| 1 | Login with a cancel-on-disconnect flag |
| 2, 3, 4 | NewOrder, CancelOrder, ModifyOrder |
| 5, 6, 7 | Accepted, Fill, Rejected |
| 8 | Heartbeat with no fields |
| 9, 10, 11 | Cancelled, Modified, BookUpdate |
| 12 | RestingOrder: a NewOrder plus its visible quantity. Snapshot files only |

Login starts at sequence 1. Increment once per client frame. Every response echoes the request sequence, ending with a heartbeat. A sequence gap yields a sequence rejection without advancing the expected number. A malformed frame closes the connection. The server supports heartbeat requests but has no idle timeout.

## Verification

```sh
cmake -S . -B build-san -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_CXX_FLAGS="-O1 -g" -DOME_BUILD_BENCH=OFF -DOME_SANITIZE=address,undefined -DOME_FUZZ=ON
cmake --build build-san -j2
OME_STEPS=2000000 ctest --test-dir build-san --output-on-failure
build-san/ome_fuzz_book -runs=200000 -max_len=1024
build-san/ome_fuzz_codec -runs=200000
cmake -S . -B build-tsan -DCMAKE_CXX_FLAGS="-O1 -g" -DOME_BUILD_BENCH=OFF -DOME_SANITIZE=thread
cmake --build build-tsan -j2
ctest --test-dir build-tsan --output-on-failure
```

Use `-DOME_HEADER_CHECKS=ON` to compile public headers independently. Lane targets are `ome_core`, `ome_infra`, `ome_net`, `ome_md`, `ome_md_net` and `ome_verify`. Append `_tests` to build each suite. The allocation test is separate because it replaces global allocation operators. It runs in Release and ASan/UBSan builds. TSan covers the SPSC stress test and concurrent server sessions. GitHub Actions also checks formatting, production code with clang-tidy, and same-run benchmark changes.

## Performance

For a native Release build and a same-host comparison, use the following commands.

```sh
cmake -S . -B build-rel -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS="-O3 -march=native"
cmake --build build-rel -j2
build-rel/ome_latency_baseline
build-rel/ome_latency
build-rel/ome_bench_baseline --benchmark_filter='BM_(Add|Cancel|Match|Sweep|Mixed)' --benchmark_repetitions=10 --benchmark_out=tree.json --benchmark_out_format=json
build-rel/ome_bench --benchmark_filter='BM_(Add|Cancel|Match|Sweep|Mixed)' --benchmark_repetitions=10 --benchmark_out=flat.json --benchmark_out_format=json
build-rel/ome_bench_compare tree.json flat.json --check
```

The comparison displays median CPU time, standard deviation and coefficient of variation. With `--check`, a missing benchmark or a median slowdown above 5% fails the command. Use `ome_bench` without the filter to include the pool, map, threaded queues and isolated tick-array, tree and sorted-vector comparisons.

The latency harness pins one CPU and warms up before measuring one million requests. It uses calibrated RDTSCP when supported and falls back to a steady clock. Each block has 14 resting adds, five successful cancellations and one nine-maker market sweep. The histogram stores 64 buckets per power of two. Percentiles report bucket floors and the maximum is exact. Timing includes measurement overhead. The throughput figure includes histogram updates.

### Local measurements

These measurements came from a shared Linux VM with three visible CPUs and a two-CPU quota, GCC 14.2, Release `-O3 -march=native`. Each cell below is the median of three one-million-request runs. These figures describe this workload on this machine. Scheduling and storage contention affect the tails.

| Core | p50 | p90 | p99 | p99.9 | Timed requests/s |
|---|---:|---:|---:|---:|---:|
| [P6 tree](bench/results/p6_latency.txt) | 110 ns | 158 ns | 648 ns | 792 ns | 4.70 M |
| [P7 pooled flat book](bench/results/p7_latency.txt) | 47 ns | 77 ns | 228 ns | 288 ns | 8.65 M |

The allocation counter observed zero allocations over 67,000 optimized requests with a reserved sink. Server encoding, session tracking, snapshots and recording sinks that outgrow their buffers can allocate.

Google Benchmark measured ten repetitions on the same host with a 25 ms minimum per benchmark and CPU 0 affinity for the two engine runs. The [full comparison](bench/results/comparison.txt) includes all sweep depths and dispersion. All eleven optimized medians improved. Several coefficients of variation rose, particularly for cancel and shallow sweeps. Recheck dispersion on an isolated host before treating the results as a regression gate.

| Median CPU per operation | [P6](bench/results/p6_baseline.json) | [P7](bench/results/p7_baseline.json) |
|---|---:|---:|
| Resting add | 68.35 ns | 32.82 ns |
| Cancel | 40.92 ns | 15.31 ns |
| Match one level | 97.13 ns | 41.56 ns |
| Sweep 64 levels | 6,674.59 ns | 1,285.01 ns |
| Mixed flow | 166.13 ns | 32.15 ns |

`build-rel/ome_md_bench` measures market-data publishing, loopback multicast latency and recovery time; see the [P29 experiment](docs/experiments/P29-multicast.md).

`build-rel/ome_hash_lab` compares the order-ID index against identity hashing, Robin Hood, Swiss-table-style and `std::unordered_map` tables. See the [P21 experiment](docs/experiments/P21-hash-tables.md).

The [infrastructure results](bench/results/p4_baseline.json) include pool versus new, flat versus unordered lookup, two pinned queue threads and the price index experiment. At 1,024 levels the flat index measured 3.07 ns per insert/erase pair, the tree 198 ns and the sorted vector 486 ns. This isolated test excludes order matching.

### End-to-end TCP measurements

One pipelined loopback client submitted 20,000 generated commands at 10,000 requests/s with the journal synced before each batch response. Each run produced 9,000 fills and zero rejects. Journal replay produced the same 57,000 binary events as offline replay. The server timer runs from the socket read that completes the request to the final response write. The client timer also includes waiting for earlier batches and delivery of the reply.

| P10 configuration | Actual requests/s | Server p50 | Server p99 | Round-trip p50 | Round-trip p99 |
|---|---:|---:|---:|---:|---:|
| [One shard](bench/results/p10_1_shard.txt) | 9,995 | 0.68 ms | 9.18 ms | 1.15 ms | 15.86 ms |
| [Two shards](bench/results/p10_2_shards.txt) | 9,995 | 0.87 ms | 7.80 ms | 1.49 ms | 31.46 ms |

The two-shard run had a higher client p99. This local run establishes a tested operating point with durable writes. It does not establish maximum throughput, linear scaling, or a production latency guarantee.
