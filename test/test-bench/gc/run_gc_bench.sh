#!/bin/bash
# gh-146 step 5.3: cms release benchmarks (design docs/koala_gc_cms.md §11.2).
#
# B2: the release build strips VERIFY and the snapshot bitmap at compile time,
# so pause data here is production-shaped; debug/asan numbers are NOT baselines.
#
# Usage: test/test-bench/gc/run_gc_bench.sh [outdir]
#   outdir defaults to a fresh /tmp/gc_bench_XXXXXX; raw logs + results.md land
#   there. Requires build/release/bin/koala (./build-release.sh or test-release).
#
# Phases:
#   A1 pause vs live heap size    cms vs stw, THREADS=1, MAX=64M, LIVE sweep
#   A2 pause vs suspended G count cms vs stw, THREADS=1, MAX=64M, GS sweep
#   B  fallback rate under pressure  cms, THREADS=4, MAX=2M and 512K
#   C  throughput @bench matrix   cms vs stw x JIT {0,1} x MAX {8M,256M}
#
# Per-cycle data source (step 5.0): KOALA_GC_DEBUG=stats stderr lines
#   gc: collection #N: ... E ms (roots R, scan S, sweep W, stw1 X, stw2 Y),
#   fallback D, total T ms
# cms pause per cycle = stw1+stw2; stw pause = elapsed (stw1/stw2 are 0).

# NOTE: no `set -u` -- env.sh expands $LD_LIBRARY_PATH unguarded (same reason
# the stress runner does not use it).

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
cd "$ROOT" || exit 2

# KOALA_PATH (imports) + fallback LD_LIBRARY_PATH; bash-only `source`
source env.sh > /dev/null 2>&1

PROF=release
BIN="build/$PROF/bin/koala"
if [ ! -x "$BIN" ]; then
    echo "SKIP: $BIN not built (run ./build-release.sh first)"
    exit 2
fi
export LD_LIBRARY_PATH="$ROOT/build/$PROF/lib:${LD_LIBRARY_PATH:-}"

OUT="${1:-$(mktemp -d /tmp/gc_bench_XXXXXX)}"
mkdir -p "$OUT"
RESULTS="$OUT/results.md"
BENCH_DIR="test/test-bench/gc"

# summarize STATSFILE -> "cycles elapsed_mean elapsed_max pause_mean pause_max f1 f2"
# pause = stw1+stw2 per cycle (cms), or elapsed when both are 0 (stw)
summarize() {
    sed -n 's/.* \([0-9.][0-9.]*\) ms (roots [0-9.]*, scan [0-9.]*, sweep [0-9.]*, stw1 \([0-9.]*\), stw2 \([0-9.]*\)), fallback \([0-9]*\),.*/\1 \2 \3 \4/p' "$1" |
    awk '{ n++; e += $1; if ($1 > em) em = $1;
           p = $2 + $3; if (p == 0) p = $1;
           ps += p; if (p > pm) pm = p;
           if ($4 == 1) f1++; if ($4 == 2) f2++ }
         END { if (n) printf "%d %.3f %.3f %.3f %.3f %d %d\n", n, e/n, em, ps/n, pm, f1+0, f2+0;
               else print "0 0 0 0 0 0 0" }'
}

# run_pause MODE WL LABEL SENTINEL MAX THREADS [BENCH_ENV...]
run_pause() {
    local mode="$1" wl="$2" label="$3" sentinel="$4" max="$5" threads="$6"
    shift 6
    local out="$OUT/$label.out" stats="$OUT/$label.stats"
    env "$@" KOALA_GC_MODE="$mode" KOALA_GC_DEBUG=stats KOALA_GC_MAX="$max" \
        KOALA_GC_PERCENT=100 KOALA_THREADS="$threads" \
        timeout 300 "$BIN" "$wl" > "$out" 2> "$stats"
    local rc=$?
    if [ "$rc" -ne 0 ] || ! grep -qF "$sentinel" "$out"; then
        echo "FAIL $label (rc=$rc) -> $out $stats"
        return 1
    fi
    read -r cycles emean emax pmean pmax f1 f2 <<< "$(summarize "$stats")"
    echo "| $label | $mode | $cycles | $emean | $emax | $pmean | $pmax | $f1 | $f2 |" >> "$RESULTS"
    echo "ok $label: cycles=$cycles pause_mean=${pmean}ms pause_max=${pmax}ms f1=$f1 f2=$f2"
}

{
    echo "# gh-146 5.3 cms release benchmarks"
    echo
    echo "date: $(date -Iseconds), host: $(uname -sr), bin: $BIN"
    echo
    echo "pause 单位 ms；cms pause=stw1+stw2/周期，stw pause=elapsed/周期；f1/f2=压力/缓冲回退次数"
    echo
    echo "| run | mode | cycles | elapsed_mean | elapsed_max | pause_mean | pause_max | f1 | f2 |"
    echo "|---|---|---|---|---|---|---|---|---|"
} > "$RESULTS"

echo "== A1: pause vs live heap size (THREADS=1, MAX=64M) =="
for mode in cms stw; do
    for live in 10000 50000 100000 200000; do
        run_pause "$mode" "$BENCH_DIR/gc_pause_heap.kl" "a1_${mode}_live${live}" \
            "pause heap ok" 64M 1 BENCH_LIVE="$live" BENCH_ROUNDS=400
    done
done

echo "== A2: pause vs suspended G count (THREADS=1, MAX=64M) =="
for mode in cms stw; do
    for gs in 0 200 1000 4000; do
        run_pause "$mode" "$BENCH_DIR/gc_pause_gcount.kl" "a2_${mode}_gs${gs}" \
            "pause gcount ok" 64M 1 BENCH_GS="$gs" BENCH_ROUNDS=1200
    done
done

echo "== B: fallback rate under pressure (cms, THREADS=4) =="
# live set ~20% of max so churn keeps used near max and cycles fall back;
# BENCH_LIVE=20000 (~1.8MB) overflowed 512K/2M and OOM-panicked (config error)
for max in 2M 512K; do
    live=8000
    if [ "$max" = "512K" ]; then live=500; fi
    run_pause cms "$BENCH_DIR/gc_pause_heap.kl" "b_cms_max${max}" \
        "pause heap ok" "$max" 4 BENCH_LIVE="$live" BENCH_ROUNDS=400
done

{
    echo
    echo "## C: throughput (@bench mean of 5, warmup 2; ms)"
    echo
} >> "$RESULTS"

echo "== C: throughput matrix (mode x JIT x MAX) =="
for mode in cms stw; do
    for jit in 0 1; do
        for max in 8M 256M; do
            label="c_${mode}_jit${jit}_max${max}"
            out="$OUT/$label.out"
            KOALA_GC_MODE="$mode" KOALA_JIT="$jit" KOALA_GC_MAX="$max" \
                KOALA_GC_PERCENT=100 KOALA_THREADS=1 \
                timeout 300 "$BIN" "$BENCH_DIR/gc_throughput.kl" ++ --test > "$out" 2>&1
            rc=$?
            if [ "$rc" -ne 0 ] || ! grep -qF "Benchmark results:" "$out"; then
                echo "FAIL $label (rc=$rc) -> $out"
                continue
            fi
            {
                echo "### $label"
                echo '```'
                sed -n '/Benchmark results:/,$p' "$out"
                echo '```'
                echo
            } >> "$RESULTS"
            echo "ok $label"
        done
    done
done

echo
echo "results: $RESULTS"