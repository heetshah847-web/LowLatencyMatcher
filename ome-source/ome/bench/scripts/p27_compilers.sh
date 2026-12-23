#!/usr/bin/env bash
# P27: build every GCC preset from scratch, run the same tests on each, train
# PGO on one stream and evaluate every build on other streams.
#
#   bench/scripts/p27_compilers.sh [out-dir] [repetitions]
#
# Environment: CMAKE (cmake binary), JOBS (default 6), CMAKE_ARGS (extra
# configure arguments, e.g. local FetchContent source directories).
# Writes $out/p27_raw.txt; summarize it with bench/scripts/p27_summary.py.
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
out="${1:-$root/build/p27}"
reps="${2:-7}"
cmake="${CMAKE:-cmake}"
ctest="$(dirname "$(command -v "$cmake")")/ctest"
jobs="${JOBS:-6}"
read -r -a extra <<<"${CMAKE_ARGS:-}"
profile="$out/pgo-profile"
raw="$out/p27_raw.txt"
evaluated=(gcc-o2 gcc-o3 gcc-o3-lto gcc-o3-pgo gcc-o3-lto-pgo)
mkdir -p "$out"
: >"$raw"
log() { echo "$*" | tee -a "$raw"; }

log "host $(uname -r) $(nproc) cpus; $(g++ --version | head -1); clang++: $(command -v clang++ || echo absent)"
log "load $(cut -d' ' -f1-3 /proc/loadavg)"

configure_and_build() {  # preset
  local dir="$out/$1"
  rm -rf "$dir"
  "$cmake" --preset "$1" -S "$root" -B "$dir" -DOME_PGO_DIR="$profile" "${extra[@]}" >"$dir.cfg.log"
  local start=$SECONDS t
  TIMEFORMAT="%R %U %S"
  t=$({ time "$cmake" --build "$dir" -j"$jobs" >"$dir.build.log" 2>&1; } 2>&1)
  log "build $1 wall_user_sys_s $t"
}

for preset in gcc-o2 gcc-o3 gcc-o3-lto gcc-pgo-generate; do configure_and_build "$preset"; done

# Training: a different generator (random mix) and seed from every evaluation.
rm -rf "$profile"
TIMEFORMAT="%R"
t=$({ time "$out/gcc-pgo-generate/ome_engine_stream" random 7 2000000 1 >>"$raw"; } 2>&1)
log "train gcc-pgo-generate random seed 7: ${t}s, $(find "$profile" -name '*.gcda' | wc -l) profiles"

for preset in gcc-o3-pgo gcc-o3-lto-pgo; do configure_and_build "$preset"; done

for preset in "${evaluated[@]}"; do
  dir="$out/$preset"
  if "$ctest" --test-dir "$dir" -j4 >"$dir.test.log" 2>&1; then
    log "tests $preset pass $(grep -o '[0-9]*% tests passed.*' "$dir.test.log" | head -1)"
  else
    log "tests $preset FAIL"
    exit 1
  fi
  for exe in ome_engine_stream ome_latency ome_server; do
    log "size $preset $exe $(size "$dir/$exe" | awk 'NR==2{print $1, $2, $3}') $(stat -c %s "$dir/$exe")"
  done
done

# Interleave builds inside each repetition so background load hits all alike.
for ((r = 1; r <= reps; ++r)); do
  for preset in "${evaluated[@]}"; do
    dir="$out/$preset"
    for mix in blocks random; do
      log "eval $preset $mix $r $("$dir/ome_engine_stream" "$mix" 42 2000000 1 | tr '\n' ' ')"
    done
    log "latency $preset $r $("$dir/ome_latency" 1000000 | tr '\n' ' ')"
  done
done
log "load $(cut -d' ' -f1-3 /proc/loadavg)"
