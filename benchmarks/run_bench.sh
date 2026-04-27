#!/usr/bin/env bash
set -euo pipefail

GDPY=${1:-./build/x86_64/gdpy}
PY=${2:-python3}
RUNS=3

pad() { printf "%-30s" "$1"; }
fmt_ms() { awk "BEGIN{printf \"%7.1f ms\", $1 * 1000}"; }

echo "GDPy vs $($PY --version 2>&1)"
echo "$(date)"
echo ""
printf "%-30s %12s %12s %10s\n" "Benchmark" "gdpy" "python3" "ratio"
printf "%s\n" "$(printf '%.0s-' {1..68})"

for bench in benchmarks/0*.py; do
    name=$(basename "$bench")

    # Warm-up + timed runs for gdpy
    gdpy_best=999999
    for r in $(seq 1 $RUNS); do
        t=$( { time $GDPY "$bench" > /dev/null; } 2>&1 | grep real | awk '{print $2}' | sed 's/m/\* 60 + /;s/s//' | bc -l )
        if awk "BEGIN{exit !($t < $gdpy_best)}"; then gdpy_best=$t; fi
    done

    # Timed runs for python3
    py_best=999999
    for r in $(seq 1 $RUNS); do
        t=$( { time $PY "$bench" > /dev/null; } 2>&1 | grep real | awk '{print $2}' | sed 's/m/\* 60 + /;s/s//' | bc -l )
        if awk "BEGIN{exit !($t < $py_best)}"; then py_best=$t; fi
    done

    ratio=$(awk "BEGIN{printf \"%.2f\", $gdpy_best / $py_best}")
    printf "%-30s %12s %12s %10sx\n" \
        "$name" \
        "$(awk "BEGIN{printf \"%7.1f ms\", $gdpy_best * 1000}")" \
        "$(awk "BEGIN{printf \"%7.1f ms\", $py_best * 1000}")" \
        "$ratio"
done
