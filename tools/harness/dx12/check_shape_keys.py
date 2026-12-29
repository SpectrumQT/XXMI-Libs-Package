"""Check reuse of complete and partial compute passes and their input dependencies."""
import configparser
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

here = Path(__file__).resolve().parent
run = Path(sys.argv[1]).resolve()


def check(root, case, expected_values, expected_calls, shader=None):
    for file in ("harness.exe", "d3d11.dll", "d3dcompiler_47.dll", "dxcompiler.dll",
                 "dxil.dll", "SPIRV-Tools-shared.dll"):
        shutil.copyfile(run / file, root / file)
    mods = root / "Mods"
    mods.mkdir()
    shutil.copyfile(here / "case" / (case + ".ini"), mods / (case + ".ini"))
    shader = shader or case
    shutil.copyfile(here / "case" / (shader + ".hlsl"), mods / (case + ".hlsl"))
    for name, value in (("base", 1), ("target", 3), ("other", 5)):
        (mods / f"{name}.buf").write_bytes(struct.pack("<f", value) * 160)
    subprocess.run([sys.executable, here.parent / "common" / "make_ini.py", root / "d3dx.ini",
                    "System.check_foreground_window=0", "System.settings_auto_save_interval=0",
                    "Logging.spike_log_threshold=0.001", "Hunting.hunting=2"], check=True)
    subprocess.run([root / "harness.exe", "meshes=8", "passes=1", "frames=30", "warmup=4", "dxil"],
                   cwd=root, check=True)
    config = configparser.ConfigParser()
    config.read(root / "d3dx_user.ini", encoding="utf-8-sig")
    label = case if shader == case else f"{case} ({shader})"
    for name, expected in expected_values.items():
        value = config.getfloat("Constants", rf"$\mods\{case}.ini\{name}")
        if value != expected:
            sys.exit(f"{label} {name}: expected {expected}, got {value}")

    # The only injected draws in these fixtures are compute dispatches.
    log = (root / "d3d11_spike_log.txt").read_text(encoding="utf-8-sig")
    calls = sum(map(int, re.findall(r"injected draw calls (\d+)", log)))
    if calls != expected_calls:
        sys.exit(f"{label}: expected {expected_calls} dispatches, got {calls}")
    if case == "shape-keys":
        # Both animations share one snapshot buffer before the input is replaced.
        animation = re.search(r"\] frame 6: (.*?)\] frame 12: ", log, re.S)
        if not animation:
            sys.exit(f"{label}: missing animation frames")
        allocations = re.findall(r"D3D12: creating a resource for a mod \(driver\) \(x(\d+)\)", animation[1])
        if sum(map(int, allocations)) > 1:
            sys.exit(f"{label}: allocated another snapshot buffer after the weight changed")
    print(f"{label}: OK")


with tempfile.TemporaryDirectory(dir=here / "bin") as folder:
    # Five full runs plus two pairs of a full run to save the prefix and a tail-only run.
    check(Path(folder), "shape-keys",
          dict(reused=2.5, animated=2, changed=3, updated=2.5, replaced=5, overwritten=1, restored=1, rebound=5), 16)
with tempfile.TemporaryDirectory(dir=here / "bin") as folder:
    check(Path(folder), "compute-reuse", dict(first=2.5, external=4, scaled=5.5, swapped=8.5), 4)
with tempfile.TemporaryDirectory(dir=here / "bin") as folder:
    # A runtime-selected parameter row is not covered by literal load tracking.
    check(Path(folder), "compute-reuse", dict(first=2.5, external=4, scaled=5.5, swapped=6), 28,
          shader="compute-indexed")
with tempfile.TemporaryDirectory(dir=here / "bin") as folder:
    # Both random expressions must run once per dispatch, even when the sampled bit repeats.
    check(Path(folder), "compute-random", dict(matches=20), 20, shader="compute-reuse")
