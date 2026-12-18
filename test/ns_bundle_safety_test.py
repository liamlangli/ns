"""Run only in a disposable project, including when testing an older ns."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ns = Path(sys.argv[1]).resolve()


def run(*args, status=0):
    proc = subprocess.run([ns, *args], cwd=root, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, timeout=90)
    log = proc.stdout.decode(errors="replace")
    assert proc.returncode == status, (args, proc.returncode, log)
    return log


with tempfile.TemporaryDirectory() as folder:
    root = Path(folder)
    source = root / "src/main.ns"
    source.parent.mkdir()
    source.write_text("fn main() {}\n")
    manifest = root / "ns.mod"
    config = '''schema = "ns.mod/v2"
name = "probe"
type = "app"
source = "src"
entry = "main.ns"
assets = ["assets"]
target = "{}"
'''
    manifest.write_text(config.format("wasm"))
    assets = root / "assets"
    assets.mkdir()
    (assets / "tracked.bin").write_bytes(bytes(range(256)))
    subprocess.run(["git", "init", "-q"], cwd=root, check=True)
    subprocess.run(["git", "add", "assets"], cwd=root, check=True)
    (assets / ".untracked").write_bytes(os.urandom(128))
    original = {p: p.read_bytes() for p in assets.iterdir()}

    def verify():
        assert {p: p.read_bytes() for p in assets.rglob("*") if p.is_file()} == original
        for name in ("index.html", "ns.svg", "ns-wasm.js"):
            assert not (root / name).exists()

    for out in ("bin/winprobe.exe", "bad.wasm", "bin/../bad.wasm",
                "assets/bad.wasm", "src/bad.wasm"):
        log = run("build", "src/main.ns", "-o", out, status=1)
        assert "overlap" in log or ".wasm output" in log, log
        verify()
    run("run", "--require-native", status=1)
    if os.name != "nt":
        (root / "linked").symlink_to(root, target_is_directory=True)
        run("build", "-o", "linked/bad.wasm", status=1)
        (root / "linked").unlink()
        (root / "bin").mkdir(exist_ok=True)
        (root / "bin/assets").symlink_to(assets, target_is_directory=True)
        run("build", "-o", "bin/bad.wasm", status=1)
        (root / "bin/assets").unlink()
        verify()
    run("build", "-o", "bin/good.wasm")
    assert (root / "bin/good.wasm").is_file()
    verify()

    manifest.write_text(config.format("eval"))
    source.write_text("""let first = [i32](7)
let early = count_later()
let later = [i32](3)
fn count_later() i32 { return later.len }
fn read_at(i: i32) i32 { return later[i] }
fn main() {
    assert early == 0
    assert count_later() == 3
    assert read_at(8) == 0
}
""")
    log = run("run", status=1)
    for part in ("index=8 length=3", "at read_at", "at main"):
        assert part in log, log
    if os.name == "nt":
        manifest.write_text(config.format("exec"))
        source.write_text('use std\nfn main() i32 { print("native probe")\n return 37 }\n')
        log = run("run", "--require-native", status=37)
        assert "native probe" in log and "probe.exe" in log, log
        assert (root / "bin/probe.exe").read_bytes()[:2] == b"MZ"
        verify()
print("PASS: bundle isolation, strict native run and array diagnostics")
