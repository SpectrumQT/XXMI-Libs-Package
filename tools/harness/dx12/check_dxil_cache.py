"""Check disk reuse and command linking across independent D3D12 processes."""
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

from check_dxil_iniparams import pixels

here = Path(__file__).resolve().parent
run = Path(sys.argv[1]).resolve()


def render(*args):
    subprocess.run([root / "harness.exe", "dxil", "frames=60", "dump=frame.bmp", *args],
                   cwd=root, stdout=subprocess.DEVNULL, timeout=60, check=True)
    return pixels(root / "frame.bmp")


with tempfile.TemporaryDirectory() as folder:
    root = Path(folder)
    for name in ("harness.exe", "d3d11.dll", "dxcompiler.dll", "dxil.dll",
                 "d3dcompiler_47.dll", "SPIRV-Tools-shared.dll"):
        shutil.copyfile(run / name, root / name)
    configure = [sys.executable, here.parent / "common/make_ini.py", root / "d3dx.ini",
                 "System.check_foreground_window=0", "Hunting.dx12_dump_hashes=1"]
    subprocess.run(configure, check=True)
    mods = root / "Mods"
    shutil.copytree(here / "case/Mods", mods)
    baseline = render()
    fixture = mods / "patch.ini"
    shutil.copyfile(here / "case/dxil-iniparams.ini", fixture)
    patched = render()
    assert patched != baseline, "fixture did not change the frame"
    cache = root / "ShaderCache/Shaders/v2/Patched/DX12"
    entries = set(cache.glob("*.bin"))
    assert entries, "missing DXIL patch cache"
    # Change the PS input semantic so the shader validates but cannot link to the VS.
    fixture.write_text('''[ShaderRegexMismatch]
shader_model = ps_6_0

[ShaderRegexMismatch.DxilPattern]
!"TEXCOORD"

[ShaderRegexMismatch.DxilPattern.Replace]
!"MISSING"
''')
    assert render() == baseline
    mismatches = set(cache.glob("*.bin")) - entries
    assert len(mismatches) == len(entries), "different PS configurations shared a file"
    for entry in mismatches:
        os.utime(entry, (1000000000, 1000000000))
    assert render() == baseline
    assert all(entry.is_file() and entry.stat().st_mtime == 1000000000 for entry in mismatches), (
        "PSO failure discarded a reproducible patch")
    shutil.copyfile(here / "case/dxil-iniparams.ini", fixture)
    for entry in entries:
        entry.unlink()
    blocked = next(iter(entries))
    blocked.mkdir()
    # Allow the background writer to finish before the frame 4 report.
    assert render("pause=2,250") == patched
    report = (root / "dx12_report.txt").read_text(errors="replace")
    assert f"background writes {len(entries) - 1} succeeded, 1 failed" in report, "incorrect write counts"
    blocked.rmdir()
    assert render() == patched
    for entry in entries:
        os.utime(entry, (1000000000, 1000000000))
    (mods / "other.ini").write_text(r"""[ShaderRegexOther]
shader_model = vs_6_0

[ShaderRegexOther.DxilPattern]
define void @vs\(\)
""")
    assert render() == patched
    assert all(entry.stat().st_mtime == 1000000000 for entry in entries), "unrelated group invalidated PS entries"
    for entry in entries:
        with entry.open("r+b") as stream:
            stream.seek(-1, os.SEEK_END)
            last = stream.read(1)[0]
            stream.seek(-1, os.SEEK_END)
            stream.write(bytes([last ^ 1]))
    assert render() == patched
    assert all(entry.stat().st_mtime != 1000000000 for entry in entries), "corrupt cache was not replaced"
    group = """[ShaderRegexSkip]
shader_model = ps_6_0
dx12_match_registers = t0 t1
handling = skip

[ShaderRegexSkip.DxilPattern]
"""
    previous = set(cache.glob("*.bin"))
    fixture.write_text(group + r"define void @ps\(\)")
    skipped = render()
    assert skipped != baseline and skipped != patched, "changed group did not replace the patch"
    matches = set(cache.glob("*.bin")) - previous
    assert matches, "command-only result was not saved"
    for entry in matches:
        os.utime(entry, (1000000000, 1000000000))
    assert render() == skipped, "cached group did not link its commands"
    assert all(entry.stat().st_mtime == 1000000000 for entry in matches), "command-only result was rewritten"
    fixture.write_text(group + r"define void @other\(\)")
    assert render() == baseline, "edited pattern reused a stale match"
    entries = set(cache.glob("*.bin")) - previous - matches
    assert len(entries) == len(matches), "negative result was not saved"
    for entry in entries:
        os.utime(entry, (1000000000, 1000000000))
    assert render() == baseline
    assert all(entry.stat().st_mtime == 1000000000 for entry in entries), "negative result was not reused"
    before = {p: p.stat().st_mtime_ns for p in cache.glob("*.bin")}
    subprocess.run([*configure, "Rendering.dx12_cache_patched_shaders=0"], check=True)
    shutil.copyfile(here / "case/dxil-iniparams.ini", fixture)
    assert render() == patched
    assert before == {p: p.stat().st_mtime_ns for p in cache.glob("*.bin")}, "disabled cache wrote a patch"
    print("dxil-cache: OK")
