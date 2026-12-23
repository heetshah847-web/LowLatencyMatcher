# P28 · Thread scheduling

**Goal.** Compare three ways an idle thread can wait for work: continuous spinning, the pipeline's adaptive polling (spin, then short sleeps) and blocking on a futex. Measure each through quiet periods, bursts and sustained load, both on dedicated cores and on fewer CPUs than threads.

## What changed

| Piece | Where |
|---|---|
| `WaitPolicy` (`spin`, `adaptive[:SPINS[:SLEEP_US]]`, `block[:SPINS]`), a futex `EventCount` and `wait_until()` | [include/ome/sched/wait.hpp](../../include/ome/sched/wait.hpp) |
| Workers, the writer's wait for shard results, the journal/publisher mailboxes and the gateway's batch-done wait all go through a `Waiter` | [src/net/pipeline.hpp](../../src/net/pipeline.hpp) |
| `ome_server ... --wait=P --stage-wait=P` (defaults `adaptive:512:10` and `block:0`, which is the old behaviour) | [apps/server.cpp](../../apps/server.cpp) |
| Lab, matrix script, summariser | [bench/sched_lab.cpp](../../bench/sched_lab.cpp), [bench/sched_matrix.sh](../../bench/sched_matrix.sh), [bench/sched_summary.py](../../bench/sched_summary.py) |

`block:N` spins N times before it blocks, so `block:20000` is a spin-then-block hybrid. The producer side calls `notify()` after every push. For `spin` and `adaptive` this does nothing. For `block` it costs one locked RMW, plus a `FUTEX_WAKE` only if the consumer is actually asleep.

**Why RMWs and not fences.** The no-lost-wake-up argument is Dekker-style: the consumer announces itself and then re-checks the queue, while the producer publishes and then looks for waiters. My first version used `seq_cst` fences on both sides. GCC's ThreadSanitizer does not model fences (`-Wtsan`). Both sides now do a `seq_cst` read-modify-write on the same `waiters_` word. Whichever RMW comes second in that word's modification order either sees the waiter (the producer) or synchronizes with the publication (the consumer).

**Why the stages got a policy too.** The first measurements showed that one request through the pipeline took about 160–230 µs whatever the worker policy was. The cause was three semaphore handoffs per batch (gateway → writer → publisher → gateway). Under WSL2 each costs about 50 µs to wake. Changing only the worker loop could not show what spinning buys, so the stage waits are now a policy of their own.

## Setup

- AMD Ryzen AI 9 HX 375 with 24 logical CPUs, WSL2 kernel 6.6.87, GCC 13.3 `-O3` (Release). Commit `6583f72`.
- **The machine was shared.** Other lanes were compiling and testing at the same time (load average 7–17), so I can't rule out preemption by unrelated work. Every cell is the median of 5 interleaved repetitions. The range is shown as [min–max]. Treat differences under about 2× as unproven.
- Pipeline: 4 shards (7 threads: 4 workers, gateway, writer, publisher), journal on `/dev/shm`, `bench::Flow` over 16 symbols. Dedicated = `taskset -c 12-23` (12 CPUs). Constrained = `taskset -c 12,13` (2 CPUs for 7 threads).
- Handoff: one SPSC queue between two threads. Each item carries its push time, so the delay is measured directly. Dedicated = 2 CPUs, constrained = 1 CPU.
- Reproduce: `bench/sched_matrix.sh BUILD OUT 5 1.5`, then `bench/sched_summary.py OUT`. Raw data: [p28_sched_matrix.txt](../../bench/results/p28_sched_matrix.txt). Summary: [p28_sched_summary.txt](../../bench/results/p28_sched_summary.txt).

## Results: pipeline, dedicated cores (12 CPUs, 7 threads)

Latency is per `execute()` call, which is one batch. "Quiet" sends one request every 1 ms. "Wake est." is the quiet p50 minus the hot single-request p50.

| worker / stage | Idle cores | Hot single p50 / p99 | Quiet 1 ms p50 / p99 | Wake est. | Burst p99 | Sustained req/s | Sustained p99 | Cores under load |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| spin / spin | 5.49 | 2.4 / 20 µs | 11.6 / 213 µs | 9 µs | 217 µs | 1.07 M [0.47–1.33] | 178 µs | 6.47 |
| spin / block | 3.70 | 148 / 252 µs | 152 / 365 µs | 10 µs | 434 µs | 242 k | 397 µs | 4.51 |
| adaptive / block (default) | 0.55 | 211 / 406 µs | 223 / 401 µs | 29 µs | 524 µs | 201 k | 512 µs | 1.39 |
| block / block | **0.00** | 166 / 295 µs | 193 / 365 µs | 21 µs | 582 µs | 263 k | 434 µs | 1.01 |
| block:20000 / block:20000 | **0.00** | 1.7 / 15 µs | 126 / 332 µs | 124 µs | 352 µs | 1.13 M [0.39–1.29] | 121 µs | 6.36 |

## Results: pipeline, fewer CPUs than threads (2 CPUs, 7 threads)

| worker / stage | Idle cores | Quiet 1 ms p50 / p99 | Burst p99 | Sustained req/s | Sustained p99 |
|---|---:|---:|---:|---:|---:|
| spin / spin | 1.84 | 26.7 / 44.0 **ms** | 39.8 ms | 2.3 k | 43.5 ms |
| spin / block | 1.83 | 6.8 / 23.3 ms | 23.9 ms | 4.2 k | 23.9 ms |
| adaptive / block (default) | 0.31 | 238 / 442 µs | 541 µs | 212 k | 533 µs |
| block / block | **0.00** | 211 / 397 µs | 614 µs | **271 k** | **451 µs** |
| block:20000 / block:20000 | 0.00 | 1.3 / 2.2 ms | 3.6 ms | 26 k | 3.8 ms |

## Results: bare handoff wake-up delay

Delay is from push to pop. Gaps are the idle time before each item.

| Policy | Idle cores | Dedicated: 10 µs gap p50 | Dedicated: 10 ms gap p50 / p99 | Dedicated sustained items/s | Constrained (1 CPU): 1 ms gap p50 / p99 | Constrained sustained items/s |
|---|---:|---:|---:|---:|---:|---:|
| spin | 0.91 | 0.5 µs | 1.6 / 83 µs | 11.6 M | 6.8 / 7.1 **ms** | 126 k |
| adaptive:512:10 | 0.13 | 21.5 µs | 58 / 160 µs | 11.8 M | 6.9 / 7.0 ms | 5.6 M |
| block:0 | **0.00** | 46 µs | 81 / 124 µs | 14.8 M | **5.4 / 20 µs** | 415 k |
| block:20000 | **0.00** | 0.5 µs | 79 / 244 µs | 13.6 M | 6.4 µs / 6.9 ms | 95 k |

## What the numbers say

1. **Spinning is fastest only when every spinner has its own CPU.** With dedicated cores, spinning everywhere brought a single request down from about 166 µs to 2.4 µs. Sustained throughput rose from 0.26 M to about 1.1 M requests/s. The price was 5.5 cores burnt while idle. With 2 CPUs for 7 threads, the same policy fell to 2.3 k requests/s with 44 ms p99. A spinner holds its CPU until the scheduler preempts it, so each handoff waits for a timeslice. On one shared CPU the bare handoff took about 7 ms.
2. **Spinning workers behind blocking stages gave little benefit.** `spin/block` used 3.7 idle cores and was barely faster than `block/block`, because the semaphore handoffs between stages still cost about 150 µs per batch. Spinning only pays when the whole path spins.
3. **Adaptive polling, the old default, beat neither alternative clearly.** It used 0.3–0.55 idle cores for 4 workers. It woke no faster than a futex (29 µs against 21 µs), and its sustained throughput was the lowest of the non-spinning policies. Its "10 µs" sleep really lasts about 50–60 µs, because Linux's default timer slack is 50 µs, so the consumer often oversleeps a short gap.
4. **Blocking is the robust choice.** It used zero idle CPU and had the best throughput and p99 when CPUs were scarce. With dedicated cores it was within 1.2× of adaptive everywhere. On a single CPU a futex wake was by far the fastest handoff (5 µs): the waker yields its CPU straight to the woken thread. On separate CPUs, WSL2 needed about 50 µs to wake an idle virtual CPU.
5. **Spin-then-block (`block:20000`) behaved as designed on dedicated cores.** Its latency and throughput were like spinning during bursts and sustained load, and it used zero idle CPU. Under constraint it was 10× worse than plain blocking: 20,000 pauses (roughly 50–100 µs) are long enough for co-scheduled threads to lose their slice. After a 1 ms gap it has already fallen asleep, so quiet requests still pay a futex wake (wake est. 124 µs, because its hot path is otherwise 1.7 µs).
6. **TCP end to end.** A short `ome_loadgen` run at 20 k requests/s against `ome_server --wait=...` ([p28_tcp_loadgen.txt](../../bench/results/p28_tcp_loadgen.txt)) varied by 10× between repetitions on the loaded machine. The loadgen itself spins, and the kernel socket path dominates, so those runs don't separate the policies.

## Decision

The default stays `adaptive:512:10` for workers and `block:0` for stages, so existing measurements stay comparable. Instead, the README and this note recommend:

- **Shared or oversubscribed hosts** (CI, laptops, containers with a CPU quota): `--wait=block --stage-wait=block`. It uses no idle CPU and gave the best tail when CPUs were scarce.
- **Dedicated, isolated cores, latency first:** `--wait=spin --stage-wait=spin`, but only with at least one CPU per pipeline thread (7 for 4 shards). Otherwise use `block:20000` on both, which keeps nearly all the burst benefit and gives idle CPUs back.

## Correctness checks

- `wait.cpp`: parsing, timeouts, ordered delivery across idle gaps, and stop wake-ups under every policy.
- `sched_pipeline.cpp`: a 3-shard pipeline under 7 worker/stage combinations, with batch sizes 1–64 and idle gaps, matches a single engine event for event. A `--wait=block --stage-wait=block:64` server matches the model over TCP, and an unknown policy exits with status 1.
- The Release and ThreadSanitizer suites pass. Under this WSL kernel, TSan needs `setarch -R` (ASLR) to start at all.

## Experiment record

| Field | Notes |
|---|---|
| Phase, date and commit | P28, 2026-12-23, `6583f72` on `lane-c-threads-ipc` |
| Question and prediction | Spinning would win on latency and lose on idle CPU, with adaptive in between. I expected oversubscription to hurt spinning, but not by three orders of magnitude, and I did not expect adaptive to be the worst on throughput. |
| Baseline and single change | Baseline `adaptive:512:10/block:0`. Each run changes only the worker and stage policies. |
| Workload, input size and seed | `bench::Flow` seed 42 over 16 symbols; 1.5 s windows per phase; 5 repetitions |
| Hardware, OS, compiler and flags | Ryzen AI 9 HX 375, WSL2 6.6.87, GCC 13.3 `-O3`, `taskset` as above |
| Correctness checks and failures | All suites pass; no mismatches |
| What surprised me and why | That stage semaphores cost most of the latency; timer slack turning 10 µs sleeps into 60 µs; same-CPU futex wake-ups being 10× faster than cross-CPU ones under WSL2 |
| Next experiment | Set `PR_SET_TIMERSLACK` to 1 ns on adaptive workers; repeat on bare-metal Linux with `isolcpus`; per-thread CPU time to split the 6.4 loaded cores between workers and stages |
