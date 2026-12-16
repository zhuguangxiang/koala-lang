#!/bin/bash
# 10C.5 E4: long-run CMS stress (docs/koala_gc_cms_v1.md E4 threshold).
# P in 1 2 4 8 x JIT {default, KOALA_JIT=0, KOALA_JIT_THRESHOLD=1} x RUNS.
# Counts the real cms_cycles each run prints; single-P and multi-P are
# summed separately, multi-P alone must reach MIN_CYCLES (extra multi-P
# runs are added until it does, bounded by MAX_EXTRA). Stops on the first
# failure and keeps its log.
# Usage: test/stress/gc_cms_stress.sh [RUNS] [MIN_CYCLES]
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT" || exit 2
source ./env.sh # reads unset variables: source before set -u
set -u
KL="${KOALA_BIN:-koala}"
# env.sh puts ~/.local/lib on LD_LIBRARY_PATH, which outranks the binary's
# RUNPATH: load the libkoala.so next to the tested binary, not an install
KL_LIB="$(cd "$(dirname "$(command -v "$KL")")/../lib" 2>/dev/null && pwd)"
if [ -n "$KL_LIB" ]; then
    export LD_LIBRARY_PATH="$KL_LIB:$LD_LIBRARY_PATH"
fi
echo "libkoala: $(env -u KOALA_JIT ldd "$(command -v "$KL")" | sed -n 's/.*libkoala.so => \([^ ]*\).*/\1/p')"
SRC="$ROOT/test/test-run/test_gc_cms_class.kl"
RUNS="${1:-100}"
MIN_CYCLES="${2:-10000}"
MAX_EXTRA="${MAX_EXTRA:-2000}"
TIMEOUT="${STRESS_TIMEOUT:-60}"
LOG="${STRESS_LOG:-/tmp/gc_cms_stress}"
mkdir -p "$LOG"

single=0
multi=0
total_runs=0

# run_one P JITTAG -> 0 ok (adds cycles), 1 failure
run_one() {
    local p="$1" jit="$2" n="$3"
    local out="$LOG/p${p}_${jit}_${n}.log"
    # env -u: an inherited KOALA_JIT / KOALA_JIT_THRESHOLD must not leak
    # into the other JIT configurations of the matrix
    local envs=(-u KOALA_JIT -u KOALA_JIT_THRESHOLD KOALA_GC=cms "KOALA_THREADS=$p")
    if [ "$jit" = "nojit" ]; then
        envs+=(KOALA_JIT=0)
    fi
    if [ "$jit" = "thr1" ]; then
        envs+=(KOALA_JIT_THRESHOLD=1)
    fi
    env "${envs[@]}" timeout "$TIMEOUT" "$KL" "$SRC" > "$out" 2>&1
    local rc=$?
    local ok=1
    if [ "$rc" -ne 0 ]; then ok=0; fi
    if [ "$(grep -c '^124434$' "$out")" -ne 4 ]; then ok=0; fi
    if ! grep -q '^cms ok$' "$out"; then ok=0; fi
    if grep -qiE 'verify|panic|AddressSanitizer|LeakSanitizer|runtime error' "$out"; then ok=0; fi
    local c
    c="$(sed -n 's/^cms_cycles=\([0-9][0-9]*\)$/\1/p' "$out" | tail -1)"
    if [ -z "$c" ] || [ "$c" -le 0 ]; then ok=0; fi
    if [ "$ok" -eq 0 ]; then
        echo "FAIL p=$p jit=$jit run=$n rc=$rc log=$out"
        echo "repro: env ${envs[*]} timeout $TIMEOUT $KL $SRC"
        return 1
    fi
    total_runs=$((total_runs + 1))
    if [ "$p" -eq 1 ]; then
        single=$((single + c))
    else
        multi=$((multi + c))
    fi
    rm -f "$out"
    return 0
}

for p in 1 2 4 8; do
    for jit in default nojit thr1; do
        cyc0=$((single + multi))
        for n in $(seq 1 "$RUNS"); do
            run_one "$p" "$jit" "$n" || exit 1
        done
        echo "p=$p jit=$jit runs=$RUNS cms_cycles=$((single + multi - cyc0))"
    done
done

extra=0
while [ "$multi" -lt "$MIN_CYCLES" ] && [ "$extra" -lt "$MAX_EXTRA" ]; do
    extra=$((extra + 1))
    run_one 8 default "x$extra" || exit 1
done

echo "runs=$total_runs extra_multi_runs=$extra"
echo "single_p_cycles=$single (degenerate path only)"
echo "multi_p_cycles=$multi (threshold $MIN_CYCLES)"
if [ "$multi" -lt "$MIN_CYCLES" ]; then
    echo "E4 FAIL: multi-P cycles below threshold"
    exit 1
fi
echo "E4 PASS"
