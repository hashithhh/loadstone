#!/usr/bin/env bash
# 1.6: SIGKILL kill test on the real filesystem (no LazyFS).
#   scripts/killtest.sh [trials=100] [seed=1]
# Discovers the test points the core defines with a short probe run, then
# kills ~30% of trials at one of them (stratified, 1.6c).
set -euo pipefail
export LODESTONE_KILLEE_CKPT_BYTES="${LODESTONE_KILLEE_CKPT_BYTES:-262144}"  # auto checkpoint every 256 KiB of WAL
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TRIALS="${1:-100}"; SEED="${2:-1}"
cmake --preset killtest >/dev/null && cmake --build --preset killtest >/dev/null
BIN="$ROOT/build/killtest/tools"
RUN="$ROOT/killtest-runs/sigkill-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$RUN"
"$ROOT/scripts/platform-info.sh" "$ROOT" > "$RUN/platform.txt"

# Probe: a few clean trials with point logging on, to learn which points exist.
LODESTONE_TEST_POINT_LOG="$RUN/points.txt" "$BIN/lodestone_killtest" --killee "$BIN/lodestone_killee" \
    --dir "$RUN/probe-data" --trials 3 --seed "$SEED" --checkpoint-p 0.2 --out "$RUN/probe.csv" >/dev/null || true
sort -u -o "$RUN/points.txt" "$RUN/points.txt" 2>/dev/null || : > "$RUN/points.txt"
echo "test points found: $(wc -l < "$RUN/points.txt")"

"$BIN/lodestone_killtest" --killee "$BIN/lodestone_killee" --dir "$RUN/data" \
    --trials "$TRIALS" --seed "$SEED" --points "$RUN/points.txt" --out "$RUN/results.csv" | tee "$RUN/log.txt"
