#!/usr/bin/env bash
# 2.3 / D3: the SIGKILL kill test with concurrent readers, plus the D3
# mutation check. Runs three builds:
#   killtest                          real store, readers on        -> must PASS
#   tsan                              real store under TSan          -> must PASS (no race reported)
#   tsan-mutant-publish-before-write  slot published before written -> must FAIL
#   scripts/killtest-d3.sh [trials=100] [seed=1] [readers=4]
# TSan runs halt on the first report, so a race ends the killee and fails its
# trial. The TSan runs use a quarter of the trials (they are ~10x slower).
set -uo pipefail
export LODESTONE_KILLEE_CKPT_BYTES="${LODESTONE_KILLEE_CKPT_BYTES:-262144}"
export LODESTONE_KILLEE_READERS="${3:-4}"
export TSAN_OPTIONS="halt_on_error=1 exitcode=66 ${TSAN_OPTIONS:-}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TRIALS="${1:-100}"; SEED="${2:-1}"
RUN="$ROOT/killtest-runs/d3-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$RUN"
"$ROOT/scripts/platform-info.sh" "$ROOT" > "$RUN/platform.txt"

run() {  # preset trials -> exit code of the runner
  local p="$1" n="$2"
  cmake --preset "$p" >/dev/null && cmake --build --preset "$p" >/dev/null || { echo "build $p failed" >&2; return 99; }
  "$ROOT/build/$p/tools/lodestone_killtest" --killee "$ROOT/build/$p/tools/lodestone_killee" \
      --dir "$RUN/$p-data" --trials "$n" --seed "$SEED" --out "$RUN/$p.csv" > "$RUN/$p.log" 2>&1
}

ok=1
run killtest "$TRIALS"; rc=$?
[[ $rc == 0 ]] && echo "real build, readers:      PASS (as required)" || { echo "real build, readers:      FAIL <- see $RUN/killtest.log"; ok=0; }
grep -E "trials failed|D3" "$RUN/killtest.log"
q=$(( (TRIALS + 3) / 4 ))
run tsan "$q"; rc=$?
[[ $rc == 0 ]] && echo "tsan build, readers:      PASS (as required, no race reported)" || { echo "tsan build, readers:      FAIL <- see $RUN/tsan.log"; ok=0; }
run tsan-mutant-publish-before-write "$q"; rc=$?
[[ $rc != 0 && $rc != 99 ]] && echo "tsan publish-before-write: FAIL (as required, the test has teeth)" \
                            || { echo "tsan publish-before-write: PASS <- the test cannot see this bug"; ok=0; }
grep -E "trials failed" "$RUN/tsan-mutant-publish-before-write.log"
echo "results: $RUN"
[[ $ok == 1 ]]
