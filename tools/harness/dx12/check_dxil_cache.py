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
    variants = ("late-pipelines", "pipelines=137", "passes=1", "heap=262144")
    unpatched_variants = render(*variants)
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
    # More shaders than lookup slots, all needing the same extension for t120.
    reference = render(*variants, "table=128")
    assert reference != unpatched_variants, "the t120 reference did not change the frame"
    assert render(*variants) == reference, "equivalent root signature extensions lost the t120 patch"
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
    fixture.write_text("""[ShaderRegexRedirect]
shader_model = ps_5_0
run = CommandListCurrent

[CommandListCurrent]
checktextureoverride = ps-t2

[CommandListSkip]
handling = skip

[Present]
if FRAME_NUMBER >= 8
    pre CommandListCurrent = ref CommandListSkip
endif
""")
    assert render() == skipped, "draw filtering ignored a redirected command list"
    fixture.write_text(r"""[ShaderRegexFallback]
shader_model = ps_5_0
dx12_fallback_for = ShaderRegex\Provider\Effect
handling = skip

[ShaderRegexFallback.DxilPattern]
define void @ps\(\)
""")
    provider = mods / "provider.ini"
    legacy = r"""namespace = Provider
[ShaderRegexEffect]
shader_model = ps_5_0

[ShaderRegexEffect.Pattern]
ret\n

[ShaderRegexEffect.Pattern.Replace]
ret\n
"""
    assert render() == baseline, "fallback ran without the provider"
    provider.write_text(legacy)
    assert render() == skipped, "fallback did not match the legacy effect"
    provider.write_text(legacy + """
[ShaderRegexEffect.InsertDeclarations]
dcl_resource_texture2d (float,float,float,float) t125
""")
    assert render() == baseline, "cached fallback used incompatible resource declarations"
    provider.write_text(legacy + r"""
[ShaderRegexEffect.DxilPattern]
define void @ps\(\)
""")
    assert render() == baseline, "cached fallback ran alongside a native DXIL effect"
    fixture.write_text(r"""[ShaderRegexFallback]
shader_model = ps_5_0
dx12_fallback_for = ShaderRegex\Provider\Effect
dx12_projection = mov r0.xyzw, v1.xyzw

[ShaderRegexFallback.DxilPattern]
define void @ps\(\)
""")
    effect = r"""namespace = Provider
[ShaderRegexEffect]
shader_model = ps_5_0

[ShaderRegexEffect.Pattern]
(?<op>mov r0\.xyzw, v1\.xyzw\n)(?<ret>ret\n)

[ShaderRegexEffect.Pattern.Replace]
${op}mov o0.xyzw, l(0.250000, 0.750000, 0.000000, 1.000000)\n${ret}
"""
    provider.write_text(effect)
    color = render()
    assert color != baseline, "projected provider did not change the frame"
    provider.write_text(effect.replace("0.250000", "0.875000"))
    edited = render()
    assert edited not in (baseline, color), "provider edit reused a stale DXIL patch"
    provider.write_text(effect.replace("${ret}", r"loop\n${ret}"))
    assert render() == baseline, "unsupported instruction left a partial patch"
    fixture.write_text(r"""[ShaderRegexView]
shader_model = ps_5_0
dx12_match_registers = t0 t1
dx12_projection = mov r0.xyzw, v1.xyzw

[ShaderRegexView.DxilPattern]
define void @ps\(\)
""")
    provider.write_text(effect)
    assert render() == color, "shared mapping required an explicit provider name"
    second = mods / "second.ini"
    second.write_text(effect.replace("Provider", "Second").replace(
        "mov o0.xyzw, l(0.250000, 0.750000, 0.000000, 1.000000)", "mul o0.xyz, o0.xyzx, l(0.500000)"))
    combined = render()
    assert combined not in (color, baseline) and render() == combined, "shared effects did not compose"
    second.write_text(second.read_text() + r"""
[ShaderRegexEffect.PatternTail]
(?<line>mul o0\.xyz, [^\n]+\n)(?<end>ret\n)
[ShaderRegexEffect.PatternTail.Replace]
${line}mov o0.xyzw, l(0.875000, 0.750000, 0.000000, 1.000000)\n${end}
""")
    assert render() == edited, "a subsequent pattern did not see the first insertion"
    second.write_text(second.read_text().replace("${end}", r"loop\n${end}"))
    assert render() == color, "failed provider affected a sibling effect"
    second.unlink()
    provider.unlink()
    shutil.copyfile(here / "case/dxil-iniparams.ini", fixture)
    provider.write_text(r"""[ShaderRegexUnusedWriter]
shader_model = ps_6_0
dx12_match_registers = t0 t1
[ShaderRegexUnusedWriter.InsertDeclarations]
dcl_uav_raw u4
[ShaderRegexUnusedWriter.DxilPattern]
define void @unused\(\)
""")
    previous = set(cache.glob("*.bin"))
    assert render() == patched
    readonly = set(cache.glob("*.bin")) - previous
    assert readonly, "an unmatched UAV candidate prevented caching a read-only patch"
    for entry in readonly:
        os.utime(entry, (1000000000, 1000000000))
    assert render() == patched
    assert all(entry.stat().st_mtime == 1000000000 for entry in readonly), "read-only patch was rebuilt"
    provider.unlink()
    before = {p: p.stat().st_mtime_ns for p in cache.glob("*.bin")}
    subprocess.run([*configure, "Rendering.dx12_cache_patched_shaders=0"], check=True)
    assert render() == patched
    assert before == {p: p.stat().st_mtime_ns for p in cache.glob("*.bin")}, "disabled cache wrote a patch"
    assert render("rootconst") == patched, "extending the signature lost the patch or root constants"
    assert render("rootconst", "bundle", "rootsig11") == patched, "bundle constants failed to merge with the parent list"
    fixture.unlink()
    untextured = render("no-srv")
    assert render("shared-srv") == baseline
    assert render("unset-srv-table") == untextured
    fixture.write_text(r"""[ShaderRegexOptional]
shader_model = ps_5_0
temps = size
[ShaderRegexOptional.InsertDeclarations]
dcl_resource_texture2d (float,float,float,float) t2
[ShaderRegexOptional.Pattern]
(?<end>^ret\n?)
[ShaderRegexOptional.Pattern.Replace]
resinfo_indexable(texture2d)(float,float,float,float) $size.x, l(0), t2.xyzw\n
discard_z $size.x\n${end}
""")
    assert render() != baseline and render("no-srv") != untextured, "the optional SRV did not read zero"
    assert render("shared-srv") == baseline, "the optional PS texture displaced a VS texture"
    assert render("unset-srv-table") == untextured, "the patch used an unset descriptor table"
    fixture.write_text(fixture.read_text().replace("discard_z", "discard_nz") + r"""
[ResourceBound]
filename = mod\test.dds

[ShaderRegexBind]
shader_model = vs_5_0
ps-t2 = ResourceBound
""")
    assert render() != baseline, "the patch did not read the bound PS texture"
    assert render("shared-srv") == baseline, "the bound PS texture displaced a VS texture"
    fixture.write_text(r"""[ShaderRegexStore]
shader_model = ps_5_0
[ShaderRegexStore.InsertDeclarations]
dcl_uav_raw u4
[ShaderRegexStore.Pattern]
(?<end>^ret\n?)
[ShaderRegexStore.Pattern.Replace]
store_raw u4.x, l(0), l(1)\nmov o0.xyzw, l(0.0, 1.0, 0.0, 1.0)\n${end}
""")
    subprocess.run([*configure, "Rendering.dx12_cache_patched_shaders=1"], check=True)
    assert render("game-uav-root") != baseline, "the store patch did not run"
    assert set(cache.glob("*.bin")) == before.keys(), "a writable patch was persisted"
    # The VS binding must run before harness.ini issues the mod draw.
    (mods / "bind.ini").write_text("""[ResourceImage]
type = RWTexture2D
format = R8G8B8A8_UNORM
width = 4
height = 4
mips = 1
array = 1
msaa = 1

[ShaderRegexBind]
shader_model = vs_5_0
ps-u4 = ResourceImage
""")
    assert render("game-uav-root") == baseline, "rejecting a texture as a raw UAV lost the mod mesh or textures"
    print("dxil-cache: OK")
