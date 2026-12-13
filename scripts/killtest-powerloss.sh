#!/usr/bin/env bash
# 1.6a/1.6b: kill test with power loss on LazyFS, then the mutation check.
#   scripts/killtest-powerloss.sh [trials=100] [seed=1]
# Builds the killtest preset and both mutants, runs the real build (must pass)
# and each mutant (must FAIL). Exit 0 only if all three verdicts are right.
set -uo pipefail
export LODESTONE_KILLEE_CKPT_BYTES="${LODESTONE_KILLEE_CKPT_BYTES:-262144}"  # auto checkpoint every 256 KiB of WAL
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TRIALS="${1:-100}"; SEED="${2:-1}"
LAZYFS="$ROOT/third_party/lazyfs/lazyfs"
[[ -x "$LAZYFS/build/lazyfs" ]] || { echo "run scripts/lazyfs-setup.sh first" >&2; exit 1; }

RUN="$ROOT/killtest-runs/powerloss-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$RUN"
"$ROOT/scripts/platform-info.sh" "$ROOT" > "$RUN/platform.txt"

for p in killtest mutant-skip-fsync mutant-ack-before-flush; do
  cmake --preset "$p" >/dev/null && cmake --build --preset "$p" >/dev/null || { echo "build $p failed" >&2; exit 1; }
done

run_one() {  # $1 = preset; prints the killtest exit code
  local preset="$1" mnt="$RUN/$1.mnt" root="$RUN/$1.root"
  mkdir -p "$mnt" "$root"
  sed "s|@RUN@|$RUN/$preset|g" "$ROOT/tools/lazyfs/lodestone.toml.in" > "$RUN/$preset.toml"
  mkdir -p "$RUN/$preset"
  mkfifo "$RUN/$preset/faults.fifo" "$RUN/$preset/faults_completed.fifo" 2>/dev/null || true
  (cd "$LAZYFS" && ./scripts/mount-lazyfs.sh -c "$RUN/$preset.toml" -m "$mnt" -r "$root" -s) >/dev/null
  for _ in $(seq 50); do mountpoint -q "$mnt" && break; sleep 0.1; done
  mountpoint -q "$mnt" || { echo "LazyFS did not mount for $preset (see $RUN/$preset/lazyfs.log)" >&2; echo 99; return; }
  "$ROOT/build/$preset/tools/lodestone_killtest" \
      --killee "$ROOT/build/$preset/tools/lodestone_killee" --dir "$mnt/data" \
      --trials "$TRIALS" --seed "$SEED" \
      --lazyfs-fifo "$RUN/$preset/faults.fifo" --lazyfs-done-fifo "$RUN/$preset/faults_completed.fifo" \
      ${POINTS:+--points "$POINTS"} --out "$RUN/$preset.csv" > "$RUN/$preset.log" 2>&1
  local rc=$?
  (cd "$LAZYFS" && ./scripts/umount-lazyfs.sh -m "$mnt") >/dev/null 2>&1 || fusermount3 -uz "$mnt"
  echo $rc
}

# Test points the core defines (1.6c): listed by a short SIGKILL probe run.
POINTS="$RUN/points.txt"
LODESTONE_TEST_POINT_LOG="$POINTS" "$ROOT/build/killtest/tools/lodestone_killtest" \
    --killee "$ROOT/build/killtest/tools/lodestone_killee" --dir "$RUN/probe-data" --trials 3 \
    --checkpoint-p 0.2 --out "$RUN/probe.csv" >/dev/null 2>&1 || true
sort -u -o "$POINTS" "$POINTS" 2>/dev/null || : > "$POINTS"
rm -rf "$RUN/probe-data"

ok=1
real=$(run_one killtest)
[[ $real == 0 ]] && echo "real build:              PASS (as required)" || { echo "real build:              FAIL  <- durability bug, see $RUN/killtest.log"; ok=0; }
[[ $real == 99 ]] && { echo "aborted: LazyFS not mounted"; exit 1; }
for m in mutant-skip-fsync mutant-ack-before-flush; do
  rc=$(run_one "$m")
  [[ $rc == 99 ]] && { echo "aborted: LazyFS not mounted"; exit 1; }
  [[ $rc != 0 ]] && printf '%-24s FAIL (as required, the test has teeth)\n' "$m:" \
                 || { printf '%-24s PASS  <- the test cannot see this bug\n' "$m:"; ok=0; }
done
tail -2 "$RUN/killtest.log"
echo "results: $RUN"
[[ $ok == 1 ]]
