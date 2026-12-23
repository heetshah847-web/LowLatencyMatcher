# P24 · Branch prediction: readable vs branchless marketability check

**Question.** Before an incoming limit order matches or rests, the engine asks whether it crosses the opposite best price. Should that decision be written as a readable `if`, or with branchless arithmetic, and how does the answer change with how predictable the order flow is?

**Answer in one line.** It depends on the flow. The readable version costs 3.0 cycles per order when outcomes are predictable and 18 cycles when they are a coin toss (about 30 cycles per mispredict). The branchless version costs a flat 4.1–5.4 cycles. The crossover is near 10% unpredictable orders (5% mispredicts). With random sides, the readable version's *side* test is already a coin toss, so branchless wins by 3.5× even when every order rests.

## What was built

| Piece | File |
|---|---|
| `crosses()` + `route_branchy()`: if/else, two output lists. `crosses_bit()` + `route_branchless()`: side mask, store to both lists, advance one. Both `noinline`. | [branch_kernels.hpp](../../bench/branch_kernels.hpp) |
| Equivalence tests: both decisions on every price 0–65,536 × both sides × 6 tops of book (including empty sides and a locked book), identical routing for batch sizes 0–4,099 | [branch_kernels.cpp](../../tests/unit/branch_kernels.cpp) |
| `perf_event_open` wrapper: cycles, instructions, branches, branch misses for the calling thread, user space only. Reports n/a when there is no PMU. | [perf_counters.hpp](../../bench/perf_counters.hpp) |
| `ome_branch_lab`: predictability sweep, alternating or random sides | [branch_lab.cpp](../../bench/branch_lab.cpp) |
| Disassembly script (measured binary, plus -O2/-O3 with source interleaved) | [p24_disasm.sh](../../bench/scripts/p24_disasm.sh) |
| Raw output | [p24_branch_lab.txt](../../bench/results/p24_branch_lab.txt), [p24_disasm.txt](../../bench/results/p24_disasm.txt) |

The kernels are a stand-in, not a change to the engine. They route a batch into marketable and resting index lists, as a gateway might before dispatch. They reuse the engine's `Price` and `Side` types and its matching rule (buy crosses at `price >= ask`, sell at `price <= bid`). `matching_engine.hpp` was not modified.

## What the compiler emitted

Both kernels are identical at `-O2` and `-O3`, and `-march=native` changes only register choice and `inc` vs `add`. Hot loop of the readable kernel (`-O3`):

```text
cmpb   $0x0,0xc(%rax)      ; side == Buy ?
mov    (%rax),%rsi
jne    sell                ; branch 1: on side
cmp    %rcx,%rsi           ; buy: price >= ask ?
jge    marketable          ; branch 2: on outcome (sell path: cmp %rbx,%rsi; jg resting)
resting:    mov %edx,(%r9,%rdi,4) ; add $1,%rdi ...
marketable: mov %edx,(%r8,%r10,4) ; add $1,%r10 ...
```

The branchless loop has no conditional jump except the loop's own back-edge: `movzbl` side, `neg` for the mask, `and`/`xor` to select the edge price, `sub`, `sub`, `xor`, `not`, `shr $63`, then two unconditional stores and two `add`s.

GCC did **not** if-convert the readable version, because the two outcomes store to different arrays. When the decision only feeds arithmetic (a loop that counts marketable orders), GCC already turns the outcome test into `setge`/`setle`. Even then it keeps a real `jne` for the side test, so "branchless" depends on how the result is used, not only on how the condition is written.

## Experiment record

| Field | Notes |
|---|---|
| Phase, date and commit | P24, 2026-12-23, branch `lane-b-perf`, first commit containing this file |
| Question and prediction | Prediction: branchless loses slightly when everything is predictable (more instructions, two stores), and wins once mispredicts pass a few percent. I expected the crossover around 2–3% unpredictable orders. It held in shape, but the crossover came later (~10%) because the readable loop is cheaper than expected. I had not predicted that random sides alone would make the readable version lose everywhere. |
| Baseline and single change | Baseline: `route_branchy`. One change: the same decision and routing written branchless. Same stream, same output buffers, same CPU. |
| Workload, input size and seed | 1,048,576 orders per stream (16 MiB input, 4 MiB per output list), top of book 999/1001. A fraction u ∈ {0, 1, 2, 5, 10, 25, 50, 100}% of orders is marketable or resting by a fair coin. The rest rest, at 0–4 ticks behind the touch. Sides alternate (default) or are random. Seed 42. Both kernels run on the identical stream, alternating which goes first, 21 repetitions after one warm-up each. |
| Hardware, OS, compiler and flags | AMD Ryzen AI 9 HX 375, WSL2 6.6.87.2, GCC 13.3, Release `-O3`, no `-march`, pinned to vCPU 2. |
| Reproduction command | `build-rel/ome_branch_lab 1048576 21 2 42` and `... 42 random`, then `bench/scripts/p24_disasm.sh build-rel` |
| Correctness checks and failures | `BranchKernels` tests pass. The lab exits non-zero if the two kernels route different counts. |
| Median, tail, throughput and spread | Tables below: medians of 21 runs. Per-run min and max of ns/order are in the raw file. |
| Memory use and hardware counters | Branchless needs the same two output lists (both sized for the batch) but writes to both on every order. Cycles and branch misses come from `perf_event_open`. This WSL2 kernel exposes a virtual PMU even though the `perf` tool itself is not installed. |
| What surprised me and why | Findings 3 and 4. |
| Decision and trade-offs | No change to the engine. Its crossing test is followed by different code paths (match loop vs rest), which cannot be made branchless the way a routing store can. For a routing or filter stage over a batch of orders from many clients, prefer the branchless form. The side alone is unpredictable in real flow, and the branchless cost is flat. Keep the readable kernel as the reference in tests. |
| Next experiment | Measure the engine's own crossing branch under realistic replayed flow (`ome_replay` streams) using the PMU wrapper around `ome_latency`. Then try `[[likely]]` / `__builtin_expect_with_probability` on the resting path to see if code layout alone moves the predictable case. |

Caveat: other sessions were compiling on the host (load average 5–16 during the runs). The ns columns move by ±20% between runs. Cycles and branch misses are counted for this thread only, so they are the columns to trust.

## Findings

**1. Predictability sweep, alternating sides** (only the outcome is unpredictable):

| unpredictable u | expected misses/order | branchy cycles | branchy misses | branchy ns | branchless cycles | branchless ns |
|---:|---:|---:|---:|---:|---:|---:|
| 0% | 0 | **2.98** | 0.0004 | 1.05 | 4.59 | 1.70 |
| 1% | 0.005 | 3.38 | 0.0058 | 1.13 | 4.57 | 1.64 |
| 2% | 0.010 | 3.03 | 0.0113 | 1.10 | 4.15 | 1.58 |
| 5% | 0.025 | 3.52 | 0.0281 | 1.48 | 4.05 | 1.68 |
| 10% | 0.050 | 4.04 | 0.0544 | 1.60 | 4.17 | 1.56 |
| 25% | 0.125 | 6.65 | 0.1321 | 2.29 | **4.34** | 1.51 |
| 50% | 0.250 | 10.38 | 0.2659 | 3.78 | 4.41 | 1.70 |
| 100% | 0.500 | 18.21 | 0.5052 | 7.96 | 5.40 | 2.40 |

Measured branch misses follow the theoretical floor u/2 closely (0.505 vs 0.500 at u = 100%), so the predictor learns the predictable part perfectly and gets the coin tosses right half the time. A straight line through the branchy column gives about **30 cycles per mispredict** ((18.21 − 2.98) / 0.505). The branchless column stays at 4.1–5.4 cycles with essentially zero misses. The crossover is at u ≈ 10%, a 5% mispredict rate.

**2. Random sides: the readable version mispredicts on the side test as well.**

| unpredictable u | branchy cycles | branchy misses | branchless cycles | speed-up |
|---:|---:|---:|---:|---:|
| 0% | 17.52 | 0.502 | 5.02 | 3.5× |
| 10% | 19.39 | 0.560 | 4.82 | 4.0× |
| 100% | 30.77 | 1.004 | 5.02 | 6.1× |

With sides drawn at random, the readable kernel's first branch is a coin toss even when every order rests. Here too, about 26 cycles per extra mispredict ((30.77 − 17.52) / 0.50). In a live book, sides from many independent clients are close to random, so this table is closer to reality than the first one.

**3. Why the predictable branchy loop is so cheap.** At 0% the readable loop retires two predicted-taken branches, one store and a few adds per order: 3 cycles. The branchless loop does about 12 dependent ALU operations and two stores, about 4.6 cycles. Branchless is therefore not free. It pays for its flat cost every time. My 2–3% crossover guess assumed a cheaper branchless body.

**4. TSC ticks are not core cycles here.** The ratio of `tsc/ord` to `cyc/ord` in the raw file varies from about 0.6 to 0.8 between rows, because the core clock moves (boost vs throttling with other builds running) while the TSC runs at a fixed ~1.9 GHz. Without the PMU, comparing RDTSC deltas between rows would have mixed frequency changes into the result.

## Limitations

- Synthetic stream with a fixed top of book. A real engine also touches the book after the decision, so the per-order cost and the cost of a mispredict (wrong-path work) will differ.
- The virtual PMU in WSL2 counts guest user-space events. Its accuracy against bare metal was not checked, but the branch-miss counts agree with theory to within 1–3%.
- No Clang build was available to see whether Clang if-converts the readable version differently (Clang is not installed; see P27).
