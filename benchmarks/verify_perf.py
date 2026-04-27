#!/usr/bin/env python3
"""Verify script for autoresearch: outputs geometric mean of gdpy/cpython ratios
on the three target benchmarks. Lower is better."""
import subprocess, sys, time, os, math

ROOT = os.path.join(os.path.dirname(__file__), '..')
GDPY = os.path.join(ROOT, 'build', 'x86_64', 'gdpy')
PY   = sys.executable
RUNS = 3
TARGETS = ['01_fib.py', '02_loop.py', '04_list_ops.py']
BENCH_DIR = os.path.dirname(os.path.abspath(__file__))

def best_time(cmd, script):
    best = float('inf')
    for _ in range(RUNS):
        t0 = time.perf_counter()
        r = subprocess.run([cmd, script], capture_output=True)
        t1 = time.perf_counter()
        if r.returncode != 0:
            return float('inf')
        best = min(best, t1 - t0)
    return best

ratios = []
for t in TARGETS:
    path = os.path.join(BENCH_DIR, t)
    gt = best_time(GDPY, path)
    pt = best_time(PY, path)
    if pt == 0 or gt == float('inf'):
        print(f"ERROR: {t} failed", file=sys.stderr)
        sys.exit(1)
    ratios.append(gt / pt)

geomean = math.exp(sum(math.log(r) for r in ratios) / len(ratios))
print(f"{geomean:.4f}")
