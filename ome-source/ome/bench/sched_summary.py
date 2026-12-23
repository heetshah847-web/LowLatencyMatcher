#!/usr/bin/env python3
"""Median and range per (mode, config, policy, scenario) from sched_matrix.sh output.

usage: bench/sched_summary.py RESULTS_FILE
"""
import collections
import statistics
import sys

METRICS = ["p50_ns", "p99_ns", "p999_ns", "cores", "req_per_s", "items_per_s",
           "in_burst_req_per_s", "wake_est_ns", "ivcsw_per_s", "vcsw_per_s", "sleeps"]

rows = collections.defaultdict(lambda: collections.defaultdict(list))
for line in open(sys.argv[1]):
    if line.startswith("#") or not line.strip():
        continue
    fields = dict(f.split("=", 1) for f in line.split() if "=" in f)
    key = (fields["mode"], fields["config"], fields["policy"], fields["scenario"])
    for metric in METRICS:
        if metric in fields:
            rows[key][metric].append(float(fields[metric]))


def fmt(metric, values):
    med = statistics.median(values)
    lo, hi = min(values), max(values)
    if metric.endswith("_ns"):
        return f"{med / 1000:.1f} [{lo / 1000:.1f}-{hi / 1000:.1f}] us"
    if metric == "cores":
        return f"{med:.2f} [{lo:.2f}-{hi:.2f}]"
    return f"{med:,.0f} [{lo:,.0f}-{hi:,.0f}]"


for key in sorted(rows):
    print(" ".join(key))
    for metric, values in rows[key].items():
        print(f"    {metric:<20} n={len(values)}  {fmt(metric, values)}")
