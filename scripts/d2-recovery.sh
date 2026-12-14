#!/usr/bin/env bash
# D2: recovery time by WAL size. Loads n confirmed inserts with no checkpoint,
# "crashes", then times Store::Open three times and reports the median.
#   scripts/d2-recovery.sh [sizes="1000 10000 100000"] [dim=128]
# Note: loading pays one flush per insert (~1 ms each on the dev laptop), so
# 100k takes minutes. Page cache is warm on reopen (dropping it needs root);
# the result says so.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SIZES="${1:-1000 10000 100000}"; DIM="${2:-128}"
cmake --preset release >/dev/null && cmake --build --preset release >/dev/null
BIN="$ROOT/build/release/tools/lodestone_recovery_bench"
RUN="$ROOT/killtest-runs/d2-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$RUN"
"$ROOT/scripts/platform-info.sh" "$ROOT" > "$RUN/platform.txt"
echo "records,dir_bytes,open_ms_median,open_ms_all,cache" | tee "$RUN/d2.csv"
for n in $SIZES; do
  d="$RUN/data-$n"
  "$BIN" load "$d" "$n" "$DIM"
  bytes=$(du -sb "$d" | cut -f1)
  times=()
  for _ in 1 2 3; do
    read -r ms size _ < <("$BIN" open "$d" "$DIM")
    [[ "$size" == "$n" ]] || { echo "recovered $size of $n records" >&2; exit 1; }
    times+=("$ms")
  done
  med=$(printf '%s\n' "${times[@]}" | sort -g | sed -n 2p)
  echo "$n,$bytes,$med,${times[*]},warm" | tee -a "$RUN/d2.csv"
  rm -rf "$d"
done
echo "results: $RUN/d2.csv"
