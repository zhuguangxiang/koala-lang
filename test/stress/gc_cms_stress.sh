#!/bin/bash
# gh-146 CMS concurrent-GC stress runner (design docs/koala_gc_cms.md §11.2).
#
# Repeats the cms regression workloads many times to catch low-frequency
# timing races that a handful of runs misses. The asan acceptance threshold
# is >= 40 repeats per workload/thread-config: issue gh-146 B4 showed a ~5%
# cycle-tail assert straddle needed ~40+ runs to surface reliably, so the
# old x6 stress sample was insufficient. This script makes that floor explicit.
#
# Usage: test/stress/gc_cms_stress.sh [profile] [repeats] [seed]
#   profile: debug | release | asan | all   (default: asan)
#   repeats: runs per workload/thread-config (default: 40, the asan minimum)
#   seed:    RNG seed for the randomized phase (default: 146, reproducible)
#
# Two phases per workload (step 5.2 hardening):
#   baseline: deterministic fixed config (512K heap, KOALA_THREADS=4 and 1,
#             KOALA_GC_PERCENT=100) — the reproducible acceptance gate, kept
#             directly comparable with the historical 0/480 metric.
#   random:   seeded random KOALA_GC_PERCENT (50..200), KOALA_GC_MAX
#             (512K..2M) and KOALA_THREADS (1..4) per run; every config is
#             logged to random_manifest.txt for replay.
# Every run (both phases) is checked for exit code AND the workload's final
# "<...> ok" sentinel, so a run that exits 0 without finishing is a failure.
#
# Workloads: test_gc_cms_pressure.kl (trigger model / OOM gate, sentinel
# "stress ok"), test_gc_cms_task_meta.kl (B1 object args/results, sentinel
# "task meta ok"), from step 6.1 test_gc_cms_dict_satb.kl (dict entries
# GC-block SATB barriers, sentinel "dict satb ok"), from steps 6.3/6.4
# test_gc_cms_collections.kl (Stack/Queue/Deque GC VALUES blocks, sentinel
# "collections satb ok") and test_gc_cms_linkedlist.kl (GC-object nodes,
# sentinel "linkedlist satb ok"), and from step 6.2 test_gc_cms_hashset.kl
# (hashset on DictMap, all APIs x three source kinds, sentinel "hashset
# satb ok" plus a deterministic "sum:" line for cms==stw comparison),
# KOALA_GC_MODE=cms.
#
# VERIFY (§11.1) is compile-time in debug/asan and absent from release; there
# is no runtime switch to set here. The snapshot bitmap (§11.3) is opt-in and
# off by default, so stress runs do not build it (B2: no debug pause inflation).
#
# Must run under bash (env.sh uses `source`); a dash/sh wrapper silently
# fails every import with "module 'std/builtin' not found".

# repo root = two levels up from this script (test/stress/)
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
cd "$ROOT" || exit 2

PROFILE="${1:-asan}"
REPEATS="${2:-40}"
SEED="${3:-146}"

# asan acceptance floor (gh-146 B4): never run fewer than 40 repeats there
if [ "$PROFILE" = "asan" ] && [ "$REPEATS" -lt 40 ]; then
    echo "note: asan stress threshold is >=40 repeats (gh-146 B4); raising $REPEATS -> 40"
    REPEATS=40
fi

# seed the randomized phase once; a fixed seed + fixed profile order makes the
# whole run reproducible (the baseline phase never touches RANDOM)
RANDOM="$SEED"

# KOALA_PATH (imports) + fallback LD_LIBRARY_PATH; bash-only `source`
source env.sh > /dev/null 2>&1

WORKLOADS="test/test-run/test_gc_cms_pressure.kl test/test-run/test_gc_cms_task_meta.kl test/test-run/test_gc_cms_dict_satb.kl test/test-run/test_gc_cms_collections.kl test/test-run/test_gc_cms_linkedlist.kl test/test-run/test_gc_cms_hashset.kl"

# final ok-line each workload prints on success (the completion sentinel)
sentinel_for() {
    case "$(basename "$1")" in
        test_gc_cms_pressure.kl) echo "stress ok" ;;
        test_gc_cms_task_meta.kl) echo "task meta ok" ;;
        test_gc_cms_dict_satb.kl) echo "dict satb ok" ;;
        test_gc_cms_collections.kl) echo "collections satb ok" ;;
        test_gc_cms_linkedlist.kl) echo "linkedlist satb ok" ;;
        test_gc_cms_hashset.kl) echo "hashset satb ok" ;;
        *) echo "ok" ;;
    esac
}

# run_one BIN WL THREADS MAX PERCENT LOGDIR LABEL
# one cms run; fails on non-zero exit OR a missing completion sentinel
run_one() {
    local bin="$1" wl="$2" threads="$3" max="$4" percent="$5" logdir="$6" label="$7"
    local sentinel rc ok
    sentinel="$(sentinel_for "$wl")"

    KOALA_GC_MODE=cms KOALA_GC_MAX="$max" KOALA_GC_PERCENT="$percent" KOALA_THREADS="$threads" \
        timeout 120 "$bin" "$wl" > "$logdir/run.out" 2>&1
    rc=$?
    ok=1
    if [ "$rc" -ne 0 ]; then
        ok=0
    elif ! grep -qF "$sentinel" "$logdir/run.out"; then
        ok=0
        rc="no-sentinel"
    fi

    if [ "$ok" -ne 1 ]; then
        cp "$logdir/run.out" "$logdir/fail_${label}.out"
        echo "FAIL $label $(basename "$wl") ${threads}P max=$max pct=$percent (rc=$rc) -> $logdir/fail_${label}.out"
        return 1
    fi
    return 0
}

run_profile() {
    prof="$1"
    bin="build/$prof/bin/koala"
    if [ ! -x "$bin" ]; then
        echo "SKIP $prof: $bin not built"
        return 0
    fi

    # force the profile's runtime ahead of any installed copy (RUNPATH fallback)
    export LD_LIBRARY_PATH="$ROOT/build/$prof/lib:$LD_LIBRARY_PATH"
    if [ "$prof" = "asan" ]; then
        export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1}"
    fi
    logdir="$(mktemp -d "/tmp/gc_cms_stress_${prof}.XXXXXX")"
    base_fail=0
    base_total=0
    rand_fail=0
    rand_total=0
    wli=0

    for wl in $WORKLOADS; do
        # baseline: deterministic fixed config, the reproducible acceptance gate
        for threads in 4 1; do
            i=0
            while [ "$i" -lt "$REPEATS" ]; do
                base_total=$((base_total + 1))
                if ! run_one "$bin" "$wl" "$threads" 512K 100 "$logdir" "${prof}_base_${wli}_${threads}_${i}"; then
                    base_fail=$((base_fail + 1))
                fi
                i=$((i + 1))
            done
        done

        # random: seeded random percent/max/threads per run, logged for replay
        i=0
        while [ "$i" -lt "$REPEATS" ]; do
            rand_total=$((rand_total + 1))
            r_threads=$(( (RANDOM % 4) + 1 ))
            r_max=$(( (RANDOM % 1537) + 512 ))
            r_pct=$(( (RANDOM % 151) + 50 ))
            echo "iter=$i wl=$(basename "$wl") threads=$r_threads max=${r_max}K percent=$r_pct" \
                >> "$logdir/random_manifest.txt"
            if ! run_one "$bin" "$wl" "$r_threads" "${r_max}K" "$r_pct" "$logdir" "${prof}_rand_${wli}_${i}"; then
                rand_fail=$((rand_fail + 1))
            fi
            i=$((i + 1))
        done
        wli=$((wli + 1))
    done

    echo "$prof baseline: fail $base_fail/$base_total | random: fail $rand_fail/$rand_total (repeats=$REPEATS seed=$SEED logs=$logdir)"
    if [ "$base_fail" -ne 0 ] || [ "$rand_fail" -ne 0 ]; then
        return 1
    fi
    return 0
}

rc=0
if [ "$PROFILE" = "all" ]; then
    for p in debug release asan; do
        run_profile "$p"
        if [ $? -ne 0 ]; then rc=1; fi
    done
else
    run_profile "$PROFILE"
    if [ $? -ne 0 ]; then rc=1; fi
fi

exit "$rc"