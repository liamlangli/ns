"""Compare native checking of many independent functions. Pass two ns binaries."""
from pathlib import Path
import statistics
import subprocess
import sys
import time

before, after = sys.argv[1:]
out = Path(__file__).resolve().parents[2] / "bin/bench/compiler"
out.mkdir(parents=True, exist_ok=True)
source = out / "wide.ns"
with source.open("w") as f:
    for i in range(50000):
        print(f"fn work_{i:05}(x: i32) i32 {{ return x }}", file=f)
    print("fn main() { assert work_49999(42) == 42 }", file=f)

samples = [[], []]
for trial in range(3):
    for i in ([0, 1] if trial % 2 == 0 else [1, 0]):
        start = time.perf_counter()
        subprocess.run([(before, after)[i], "check", "--target", "native", source], check=True)
        samples[i].append(time.perf_counter() - start)
print("Seconds", samples)
old, new = map(statistics.median, samples)
print(f"Median {old:.4f}s -> {new:.4f}s ({old/new:.1f}x)")
