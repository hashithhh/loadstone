#!/usr/bin/env bash
# D2 (phase 3.3a): compare loading the HNSW file, rebuilding from a snapshot,
# and replaying the whole WAL. Report medians of three warm-cache opens.
#   scripts/d2-index.sh [sizes="10000 100000"] [dim=128]
# Each size pays for two loads with one flush per insert, so 100k takes minutes.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SIZES="${1:-10000 100000}"; DIM="${2:-128}"
cd "$ROOT"
cmake --preset release >/dev/null && cmake --build --preset release >/dev/null
BIN="$ROOT/build/release/tools/lodestone_recovery_bench"
RUN="$ROOT/killtest-runs/d2-index-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$ROOT/killtest-runs"
mkdir "$RUN"
"$ROOT/scripts/platform-info.sh" "$ROOT" > "$RUN/platform.txt"
echo "records,case,open_ms_median,open_ms_all,index_ms_median,dir_bytes,cache" | tee "$RUN/d2-index.csv"

measure() {
  local n="$1" d="$2" label="$3"
  local bytes result ms size loaded rebuilt replayed index_ms med index_med
  local times=() index_times=()
  bytes=$(du -sb "$d" | cut -f1)
  for _ in 1 2 3; do
    result=$("$BIN" open "$d" "$DIM")
    read -r ms size loaded rebuilt replayed index_ms <<< "$result"
    [[ "$size" == "$n" ]] || { echo "$label: recovered $size of $n records" >&2; exit 1; }
    case "$label" in
      "index file loaded")
        [[ "$loaded" == 1 ]] || { echo "$label: expected index_loaded=1, got $loaded" >&2; exit 1; }
        ;;
      "index rebuilt from snapshot")
        [[ "$loaded" == 0 && "$rebuilt" == "$n" ]] || {
          echo "$label: expected index_loaded=0 and nodes_rebuilt=$n, got $loaded and $rebuilt" >&2
          exit 1
        }
        ;;
      "WAL replay incl. graph inserts")
        [[ "$replayed" == "$n" ]] || { echo "$label: replayed $replayed of $n nodes" >&2; exit 1; }
        ;;
    esac
    times+=("$ms")
    index_times+=("$index_ms")
  done
  med=$(printf '%s\n' "${times[@]}" | sort -g | sed -n 2p)
  index_med=$(printf '%s\n' "${index_times[@]}" | sort -g | sed -n 2p)
  echo "$n,$label,$med,${times[*]},$index_med,$bytes,warm" | tee -a "$RUN/d2-index.csv"
}

for n in $SIZES; do
  d="$RUN/data-$n"
  "$BIN" load-ckpt "$d" "$n" "$DIM"
  measure "$n" "$d" "index file loaded"
  # Open never rewrites the index file, so all three opens will rebuild it.
  rm "$d"/index/*.hnsw
  measure "$n" "$d" "index rebuilt from snapshot"
  rm -rf "$d"

  d="$RUN/data-wal-$n"
  "$BIN" load "$d" "$n" "$DIM"
  measure "$n" "$d" "WAL replay incl. graph inserts"
  rm -rf "$d"
done
echo "results: $RUN/d2-index.csv"
