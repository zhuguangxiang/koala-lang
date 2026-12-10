#!/usr/bin/env bash
# Koala vs Go vs LuaJIT vs Lua benchmark table (hyperfine mean, ms).
#
# usage: ./bench-table.sh [bench ...]      e.g. ./bench-table.sh fib tak
#   BUILD=build/debug ./bench-table.sh      use another koala build (default build/release)
#   RUNS=10 WARMUP=3 ./bench-table.sh       hyperfine runs / warmup
#
# koala runs with all the optimizations: inline (default), recursive-self-inline, domtree, unroll.
# The Go column is the `go build` binary of bench/go/<bench>.go (`-' becomes `_',
# e.g. loop-sum -> loop_sum.go); a bench without that file shows `-'.
# The table is printed and written to bench-table.md.

set -e
cd "$(dirname "$0")"
source env.sh

BUILD=${BUILD:-build/release}
RUNS=${RUNS:-10}
WARMUP=${WARMUP:-3}
KOALA_OPTS=${KOALA_OPTS:-"--domtree --unroll --recursive-self-inline --strip-lineinfo"}

# koala spawns koalac from PATH and loads libkoala.so: use the ones of the same
# build (LD_LIBRARY_PATH is searched before the binary's RUNPATH).
export PATH="$PWD/$BUILD/bin:$PATH"
export LD_LIBRARY_PATH="$PWD/$BUILD/lib:$LD_LIBRARY_PATH"
[ "$(command -v koalac)" = "$PWD/$BUILD/bin/koalac" ] || { echo "koalac not found in $BUILD/bin" >&2; exit 1; }

BENCHES=("$@")
[ ${#BENCHES[@]} -gt 0 ] || BENCHES=(tak loop-sum test_float_arith fib test_logic_chain test_float_logic sum ack shuffle)

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# rounded mean in ms of a command, `-` if it fails
measure() {
    local mean
    mean=$(hyperfine --warmup "$WARMUP" --min-runs "$RUNS" -N --style basic --time-unit millisecond \
        "$1" 2>/dev/null | grep 'Time (mean' | grep -oE '[0-9.]+' | head -1)
    if [ -n "$mean" ]; then awk -v m="$mean" 'BEGIN { printf "%.0f", m }'; else echo "-"; fi
}

# build the Go analogue of a bench into tmp and print the binary; nothing if there is no such file
go_bin() {
    local g=${1//-/_}
    if [ -f "bench/go/$g.go" ]; then
        mkdir -p "$tmp/go"
        go build -o "$tmp/go/$g" "bench/go/$g.go" && echo "$tmp/go/$g" || echo "warning: cannot build bench/go/$g.go" >&2
    fi
}

# the optimized koala (JIT and interpreter) prints the same as the koala without the optimizations
check() {
    local b=$1 ref out
    ref=$(KOALA_JIT=0 koala "bench/$b.kl" 2>&1)
    for j in 1 0; do
        out=$(KOALA_JIT=$j koala "bench/$b.kl" ++ $KOALA_OPTS 2>&1)
        [ "$out" = "$ref" ] || echo "warning: $b KOALA_JIT=$j ++ $KOALA_OPTS prints '$out', expected '$ref'" >&2
    done
}

out=bench-table.md
{
    echo "koala: $BUILD, ++ $KOALA_OPTS; go: $(go version 2>/dev/null | cut -d' ' -f3); mean of >= $RUNS runs (ms)"
    echo
    echo "| bench | koala JIT | koala 解释 | go | luajit JIT | luajit 解释 | lua5.4 | koala JIT 加速 | vs luajit JIT | vs go |"
    echo "|---|---|---|---|---|---|---|---|---|---|"
} | tee "$out"

for b in "${BENCHES[@]}"; do
    check "$b"
    kj=$(KOALA_JIT=1 measure "koala bench/$b.kl ++ $KOALA_OPTS")
    ki=$(KOALA_JIT=0 measure "koala bench/$b.kl ++ $KOALA_OPTS")
    gb=$(go_bin "$b" || true)
    go='-'
    if [ -n "$gb" ]; then go=$(measure "$gb"); fi
    lj=$(measure "luajit bench/$b.lua")
    li=$(measure "luajit -joff bench/$b.lua")
    l5=$(measure "lua5.4 bench/$b.lua")
    # speed = interpreter / JIT; vs luajit JIT and vs go, from the JIT column
    awk -v b="$b" -v kj="$kj" -v ki="$ki" -v go="$go" -v lj="$lj" -v li="$li" -v l5="$l5" 'BEGIN {
        speed = "-"; vsj = "-"; vsg = "-"
        if (kj != "-" && ki != "-") speed = sprintf("%.1f×", ki / kj)
        if (kj != "-" && lj != "-") {
            if (kj <= lj) vsj = "koala 胜 " sprintf("%.2f", lj / kj) "× 🏆"
            else vsj = "luajit " sprintf("%.2f", kj / lj) "×"
        }
        if (kj != "-" && go != "-") {
            if (kj <= go) vsg = "koala 胜 " sprintf("%.2f", go / kj) "× 🏆"
            else vsg = "go " sprintf("%.2f", kj / go) "×"
        }
        printf "| %s | %s | %s | %s | %s | %s | %s | %s | %s | %s |\n", b, kj, ki, go, lj, li, l5, speed, vsj, vsg
    }' | tee -a "$out"
done
