"""Shuffle independent overloads and verify dispatch against an arithmetic oracle."""
from pathlib import Path
import random
import subprocess
import sys
import tempfile

ns = Path(sys.argv[1]).resolve()
rng = random.Random(756)
with tempfile.TemporaryDirectory() as work:
    source = Path(work) / "overloads.ns"
    for trial in range(10):
        definitions = []
        calls = []
        for i in range(80):
            name = f"func_{rng.getrandbits(32):08x}"
            definitions.extend([
                f"fn {name}(x: i32) i32 {{ return x + {i} }}",
                f"fn {name}(x: f32) f32 {{ return x - {i}.0 }}",
            ])
            calls.extend([
                f"assert {name}(2) == {2 + i}",
                f"assert {name}(2.0) == {2 - i}.0",
            ])
        rng.shuffle(definitions)
        source.write_text("\n".join(definitions + ["fn main() {"] + calls + ["}"]))
        for flags in ([], ["--cpu"]):
            subprocess.run([ns, "run", *flags, source], check=True)
print("PASS: 800 shuffled overload pairs in eval and ns_cpu.")
