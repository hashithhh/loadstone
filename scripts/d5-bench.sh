#!/usr/bin/env bash
# D5 (phase 4.3): Lodestone vs hnswlib vs FAISS on SIFT1M, every system in its
# own process, RUNS times each, interleaved (run 1 of every system, then run 2,
# ...) so slow drift on the machine spreads over all systems.
#
#   scripts/baselines-setup.sh && cmake --preset bench && cmake --build --preset bench
#   scripts/d5-bench.sh <sift_dir> <out_dir> [runs=3]
#   python3 scripts/d5-report.py <out_dir>/d5.csv > <out_dir>/report.md
#
# Searches are single-threaded and latency-sensitive: run nothing else on the
# machine meanwhile. Takes ~2 h on a 4-vCPU cloud VM.
set -euo pipefail
sift=$1
out=$2
runs=${3:-3}
bin=build/bench/tools/lodestone_ann_bench
mkdir -p "$out"
work=$(mktemp -d "${TMPDIR:-/tmp}/d5-work.XXXX")
{
  scripts/platform-info.sh "$work"
  echo "baselines:   $(tr '\n' ' ' < build/baselines/VERSIONS)"
  echo "governor:    $(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null || echo 'n/a (no cpufreq: VM)')"
  echo "vcpus:       $(nproc), mem $(free -g | awk '/Mem:/{print $2}') GiB"
  echo "cpu flags:   $(grep -o -w -E 'avx2|fma|avx512f' /proc/cpuinfo | sort -u | xargs)"
} > "$out/platform.txt"
cat "$out/platform.txt"

for r in $(seq 1 "$runs"); do
  for s in lodestone-store hnswlib faiss-hnsw; do
    echo "== run $r: $s ($(date +%T))"
    "$bin" "$s" "$sift" --work "$work" --out "$out/d5.csv" --run "$r" > "$out/$s-run$r.log" 2>"$out/$s-run$r.err"
    grep -E '^build|^notes' "$out/$s-run$r.log"
  done
done
# Cross-checks, one run each: the index without the store around it, and the
# exact scan on 1,000 queries (FAISS IndexFlatL2).
echo "== lodestone (index only) ($(date +%T))"
"$bin" lodestone "$sift" --work "$work" --out "$out/d5.csv" --run 1 > "$out/lodestone-run1.log" 2>"$out/lodestone-run1.err"
echo "== faiss-flat ($(date +%T))"
"$bin" faiss-flat "$sift" --queries 1000 --work "$work" --out "$out/d5.csv" --run 1 > "$out/faiss-flat-run1.log" 2>"$out/faiss-flat-run1.err"
rm -rf "$work"
echo "done $(date +%T)"
