#!/usr/bin/env python3
"""Benchmark GDPy vs CPython3 on representative workloads."""
import subprocess, sys, time, os

GDPY  = os.path.join(os.path.dirname(__file__), '..', 'build', 'x86_64', 'gdpy')
PY    = sys.executable
RUNS  = 5
BENCH_DIR = os.path.dirname(__file__)

def time_run(cmd, script, runs):
    best = float('inf')
    for _ in range(runs):
        t0 = time.perf_counter()
        subprocess.run([cmd, script], capture_output=True, check=True)
        t1 = time.perf_counter()
        best = min(best, t1 - t0)
    return best

py_ver = subprocess.check_output([PY, '--version'], text=True).strip()
gdpy_ver = 'GDPy'
print(f"{gdpy_ver} vs {py_ver}")
print(time.strftime('%c'))
print()
print(f"{'Benchmark':<28} {'gdpy':>10} {'cpython':>10} {'ratio':>8}")
print('-' * 60)

benchmarks = sorted(
    f for f in os.listdir(BENCH_DIR)
    if f.endswith('.py') and f[0].isdigit()
)

for bench in benchmarks:
    path = os.path.join(BENCH_DIR, bench)
    try:
        gt = time_run(GDPY, path, RUNS)
        pt = time_run(PY,   path, RUNS)
        ratio = gt / pt
        bar = '█' * int(ratio * 4)
        print(f"{bench:<28} {gt*1000:>8.1f}ms {pt*1000:>8.1f}ms {ratio:>7.2f}x  {bar}")
    except subprocess.CalledProcessError as e:
        print(f"{bench:<28} ERROR: {e}")

print()
print(f"ratio < 1.0 means GDPy is faster than CPython")
