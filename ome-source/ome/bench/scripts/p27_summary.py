#!/usr/bin/env python3
"""Summarize p27_compilers.sh output: medians across repetitions per build.

usage: p27_summary.py p27_raw.txt
"""
import re
import statistics
import sys
from collections import defaultdict

builds, build_time, sizes, tests = [], {}, {}, {}
evals = defaultdict(list)    # (build, mix) -> [(mreq, p50, p99, cycles, instructions, misses)]
digests = defaultdict(set)   # mix -> digests
latency = defaultdict(list)  # build -> [(req/s, p50, p99)]

for line in open(sys.argv[1], encoding="utf-8"):
    f = line.split()
    if not f:
        continue
    if f[0] == "build":
        build_time[f[1]] = tuple(float(x) for x in f[3:6])
    elif f[0] == "tests":
        tests[f[1]] = " ".join(f[2:])
    elif f[0] == "size":
        sizes[(f[1], f[2])] = (int(f[3]), int(f[6]))  # text bytes, file bytes
        if f[1] not in builds:
            builds.append(f[1])
    elif f[0] == "eval":
        m = re.search(r"digest=(\w+).*median ([\d.]+).*p50 (\d+) p90 \d+ p99 (\d+)", line)
        digests[f[2]].add(m.group(1))
        c = re.search(r"cycles ([\d.]+) instructions ([\d.]+) branch-misses ([\d.]+)", line)
        hw = tuple(float(x) for x in c.groups()) if c else (0.0, 0.0, 0.0)
        evals[(f[1], f[2])].append((float(m.group(2)), int(m.group(3)), int(m.group(4))) + hw)
    elif f[0] == "latency":
        t = re.search(r"throughput=(\d+)", line)
        a = re.search(r"\ball\s+\d+\s+(\d+)\s+\d+\s+(\d+)", line)
        latency[f[1]].append((int(t.group(1)), int(a.group(1)), int(a.group(2))))


def med(rows, i):
    return statistics.median(r[i] for r in rows)


def spread(rows, i):
    v = [r[i] for r in rows]
    return f"{min(v):.1f}-{max(v):.1f}"


base = "gcc-o3"
print("| build | build wall s | build CPU s | tests | ome_engine_stream text KiB | ome_server text KiB |")
print("|---|---:|---:|---|---:|---:|")
for b in builds:
    w, u, s = build_time[b]
    print(f"| {b} | {w:.0f} | {u + s:.0f} | {tests.get(b, '?').replace(' tests passed', '')} | "
          f"{sizes[(b, 'ome_engine_stream')][0] / 1024:.1f} | {sizes[(b, 'ome_server')][0] / 1024:.1f} |")
for mix in ("blocks", "random"):
    rows = evals[(base, mix)]
    print(f"\n{mix} seed 42, {len(rows)} reps. Mreq/s median (min-max), latency medians ns, "
          f"change vs {base}")
    print("| build | Mreq/s | range | vs O3 | p50 | p99 | cycles/req | vs O3 | instr/req | miss/req |")
    print("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
    ref = med(evals[(base, mix)], 0)
    ref_cyc = med(evals[(base, mix)], 3) or 1
    for b in builds:
        r = evals[(b, mix)]
        print(f"| {b} | {med(r, 0):.2f} | {spread(r, 0)} | {100 * (med(r, 0) / ref - 1):+.1f}% | "
              f"{med(r, 1):.0f} | {med(r, 2):.0f} | {med(r, 3):.1f} | "
              f"{100 * (med(r, 3) / ref_cyc - 1):+.1f}% | {med(r, 4):.1f} | {med(r, 5):.3f} |")
    print(f"digests: {'identical' if len(digests[mix]) == 1 else 'DIFFER ' + str(digests[mix])}")
print("\nome_latency (baseline flow seed 42; untrained translation unit in PGO builds)")
print("| build | requests/s | p50 ns | p99 ns |")
print("|---|---:|---:|---:|")
for b in builds:
    r = latency[b]
    print(f"| {b} | {med(r, 0) / 1e6:.2f} M | {med(r, 1):.0f} | {med(r, 2):.0f} |")
