#!/usr/bin/env bash
# P28 matrix: every wait policy on dedicated cores and on fewer CPUs than
# threads, repeated and interleaved so slow drifts hit every policy alike.
#   bench/sched_matrix.sh BUILD_DIR OUT_FILE [REPS] [SECONDS]
# Dedicated: the pipeline gets 12 CPUs for its 7 threads (4 workers, gateway,
# writer, publisher); handoff gets 2 CPUs for 2 threads. Constrained: the
# pipeline gets 2 CPUs and handoff 1. Change the CPU lists below to suit.
set -euo pipefail
build=$1
out=$2
reps=${3:-5}
seconds=${4:-1.5}
dedicated_pipeline=12-23
constrained_pipeline=12,13
dedicated_handoff=12,13
constrained_handoff=12
pipeline_policies=("spin spin" "spin block" "adaptive block" "block block"
                   "block:20000 block:20000")
handoff_policies=(spin adaptive block block:20000)

{
  echo "# $(date -Is) $(uname -r) $(nproc) CPUs, load: $(cut -d' ' -f1-3 /proc/loadavg)"
  echo "# $(grep -m1 'model name' /proc/cpuinfo)"
  for rep in $(seq 1 "$reps"); do
    for config in dedicated constrained; do
      cpus_var=${config}_pipeline
      for pair in "${pipeline_policies[@]}"; do
        read -r worker stage <<<"$pair"
        taskset -c "${!cpus_var}" "$build/ome_sched_lab" pipeline "$worker" 4 "$seconds" "$stage" |
          sed "s/^/rep=$rep config=$config mode=pipeline cpus=${!cpus_var} /"
      done
      cpus_var=${config}_handoff
      for policy in "${handoff_policies[@]}"; do
        taskset -c "${!cpus_var}" "$build/ome_sched_lab" handoff "$policy" |
          sed "s/^/rep=$rep config=$config mode=handoff cpus=${!cpus_var} /"
      done
    done
  done
  echo "# done $(date -Is), load: $(cut -d' ' -f1-3 /proc/loadavg)"
} >"$out"
