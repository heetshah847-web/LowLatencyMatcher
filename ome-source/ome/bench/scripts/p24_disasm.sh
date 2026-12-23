#!/usr/bin/env bash
# P24: show the machine code GCC emits for both marketability kernels.
#   bench/scripts/p24_disasm.sh [build-dir] [extra flags...]
# Part 1 disassembles the measured ome_branch_lab from the build directory.
# Part 2 rebuilds the lab with -g at -O2 and -O3 (plus any extra flags) and
# interleaves source lines (objdump -S) so each instruction can be traced.
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
build="${1:-$root/build-rel}"
shift || true
cxx="${CXX:-g++}"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

kernels() {  # print the two kernel bodies from an object or executable
  objdump "$@" --no-show-raw-insn -C -M att |
    awk '/^[0-9a-f]+ </{p = /<ome::bench::route_branch(y|less)\(/} /^Disassembly/{p=0} p'
}

echo "### measured binary: $build/ome_branch_lab"
kernels -d "$build/ome_branch_lab"

for opt in -O2 -O3; do
  echo "### $cxx $opt -gdwarf-4 $* (source interleaved)"
  "$cxx" -std=c++20 "$opt" -gdwarf-4 "$@" -I"$root/include" -I"$root" "$root/bench/branch_lab.cpp" \
    -o "$tmp/lab" -pthread
  kernels -d -S "$tmp/lab" | sed "s#$root/##"
done
