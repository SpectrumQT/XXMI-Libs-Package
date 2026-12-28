"""Compare original, skipped and reloaded Vulkan pictures with a retained module."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from check import execute, fnv64


def main(features, corpus):
    harness = Path(__file__).resolve().parents[1]
    release = harness.parents[1] / "x64" / "Release"
    rows = subprocess.check_output([features, corpus, "--measure"], text=True).splitlines()
    token = next(row.split("\t")[2] for row in rows if row.startswith("day.spirv\t"))
    compute = next(row.split("\t")[2] for row in rows if row.startswith("sync.spirv\t"))
    dxbc = next(row.split("\t")[2] for row in rows if row.startswith("day.dxbc\t"))
    original = ""
    family = f"[FingerprintOverrideMap]\nmatch_mode = family\nmatch_fingerprint = {token}\nhandling = skip\n"
    strict = family.replace("family", "strict")
    with tempfile.TemporaryDirectory() as temp:
        root = Path(temp)
        for name in ("d3d11.dll", "dxcompiler.dll", "dxil.dll", "d3dcompiler_47.dll", "SPIRV-Tools-shared.dll"):
            shutil.copyfile(release / name, root / name)
        vk = harness / "vk/bin"
        for name in ("harness.exe", "vs.spv"):
            shutil.copyfile(vk / name, root / name)
        subprocess.run(["dxc", "-spirv", "-fspv-entrypoint-name=main", "-DUPDATE", "-O3", "-T", "ps_6_0",
                        "-E", "mapPS", "-Fo", root / "ps.spv", Path(__file__).with_name("fingerprint.hlsl")], check=True)
        exact = f"[ShaderOverrideSkip]\nhash = {fnv64((root / 'ps.spv').read_bytes())}\nhandling = skip\n"
        regex = f"""[FingerprintRegexSkip]
shader_model = ps_5_0
match_mode = family
match_fingerprint = {token}
handling = skip
[FingerprintRegexSkip.SpirvPattern]
OpStore
"""
        for name, flags in [("night", ["-DNIGHT"]), ("partial", ["-DPARTIAL"]), ("depth", ["-DDEPTH"]),
                            ("depth-night", ["-DDEPTH", "-DNIGHT"])]:
            subprocess.run(["dxc", "-spirv", "-fspv-entrypoint-name=main", *flags, "-O3", "-T", "ps_6_0",
                            "-E", "mapPS", "-Fo", root / f"{name}.spv", Path(__file__).with_name("fingerprint.hlsl")], check=True)
        fix = f"[FingerprintFixMap]\nmatch_mode = family\nmatch_fingerprint = {token}\nreplace_spirv = night.spv\n"

        def render(before, after, marking=None, *, late_entry=False, dispatch=False, capture=False):
            for path, rule in [("d3dx.ini", before), ("next.ini", after)]:
                ini = root / path
                hunting = ["Hunting.hunting=1", "Hunting.repeat_rate=1", "Hunting.next_indexbuffer=NO_VK_F22",
                           f"Hunting.marking_mode={marking}"] if marking else []
                subprocess.run([sys.executable, harness / "common/make_ini.py", ini, "Loader.target=harness.exe",
                                "Loader.require_admin=false", "System.check_foreground_window=0",
                                "Hunting.reload_config=NO_VK_F19" if path == "d3dx.ini" else "Hunting.reload_config=VK_F10",
                                "Rendering.vk_backend=native", f"Hunting.capture_shader_fingerprints={int(capture)}",
                                *hunting], check=True)
                with ini.open("a") as output:
                    output.write("\n" + rule)
            args = ["--pool", "--frames", "16", "--min-seconds", "0.2", "--switch-ini"]
            if late_entry:
                args.append("--late-entry")
            if dispatch:
                args.append("--compute")
            result = execute(root / "harness.exe", args, root)
            return next(line for line in result.splitlines() if line.startswith(b"picture checksum"))

        base = render(original, original)
        skipped = render(exact, exact)
        replaced = render(fix, fix)
        print(base, skipped, replaced, flush=True)
        assert len({base, skipped, replaced}) == 3
        filtered = fix + regex.replace("handling = skip", "filter_index = 4")
        assert render(filtered, filtered) == replaced
        shutil.copyfile(Path(corpus) / "sync.spirv", root / "cs.spv")
        callback = """[Constants]
global $dispatched = 0
{selector}
post $dispatched = 1
[ShaderOverrideDraw]
hash = {pixel}
if $dispatched == 1
    handling = skip
endif
"""
        mods = root / "Mods"
        mods.mkdir(exist_ok=True)
        probe = mods / "dispatch.ini"
        pixel = fnv64((root / "ps.spv").read_bytes())
        probe.write_text(callback.format(pixel=pixel, selector=f"[FingerprintOverrideCompute]\nmatch_fingerprint = {compute}"))
        assert render(original, original) == base
        assert render(original, original, dispatch=True) == skipped
        cs_hash = fnv64((root / "cs.spv").read_bytes())
        probe.write_text(callback.format(pixel=pixel, selector=f"[ShaderOverrideCompute]\nhash = {cs_hash}"))
        assert render(original, original, dispatch=True) == base
        assert render(original, original, dispatch=True, capture=True) == base
        probe.unlink()
        assert render(fix + regex, fix + regex) == skipped
        assert render(strict, family) == skipped
        assert render(family, strict) == base
        assert render(regex, regex) == skipped
        assert render(regex, regex.replace("OpStore", "OpKill")) == base
        assert render(regex, regex.replace("family", "strict")) == base
        assert render(fix, original) == base
        assert render(fix, fix.replace("night", "partial")) == base
        assert render(original, fix) == replaced
        assert render(fix, fix, "skip") == skipped
        assert render(fix, fix, "original") == base
        assert render(fix, fix.replace("night", "depth-night")) == base
        shutil.copyfile(root / "depth.spv", root / "ps.spv")
        depth = render(original, original)
        assert depth != skipped
        common = strict.replace(token, dxbc)
        assert render(common, common) == depth
        shutil.copyfile(root / "night.spv", root / "ps.spv")
        assert render(original, original) == replaced

        subprocess.run(["dxc", "-spirv", "-fspv-target-env=vulkan1.2", "-fspv-entrypoint-name=main",
                        "-O3", "-T", "ps_6_0", "-E", "mapPS", "-Fo", root / "main.spv",
                        Path(__file__).with_name("fingerprint.hlsl")], check=True)
        subprocess.run(["glslangValidator", "--stdin", "--target-env", "vulkan1.2", "-S", "frag",
                        "--source-entrypoint", "main", "-e", "secondary", "-o", root / "secondary.spv"],
                       input="""#version 450
layout(location=4) out vec4 c;
layout(set=0,binding=1,std140) uniform Data { vec4 value; } b;
void main() { c = b.value; }""",
                       text=True, check=True)
        subprocess.run(["spirv-link", "--target-env", "vulkan1.2", root / "main.spv", root / "secondary.spv",
                        "-o", root / "ps.spv"], check=True)
        subprocess.run(["spirv-val", "--target-env", "vulkan1.2", root / "ps.spv"], check=True)
        gate = (f"[FingerprintRegexMap]\nmatch_fingerprint = {dxbc}\nshader_model = ps_5_0\n"
                "handling = skip\n[FingerprintRegexMap.Pattern]\ndcl_output o0\n")
        main_picture = render(original, original)
        assert main_picture != skipped and render(gate, gate) == skipped
        for declaration in ("dcl_output o4", "dcl_constantbuffer CB0"):
            secondary = gate.replace("dcl_output o0", declaration)
            assert render(secondary, secondary) == main_picture, declaration
        legacy = ("[ShaderRegexLegacy]\nshader_model = ps_5_0\nhandling = skip\n"
                  "[ShaderRegexLegacy.Pattern]\ndcl_constantbuffer CB0\n")
        assert render(legacy, legacy) == skipped
        assert render(gate, gate, late_entry=True) == main_picture, "ambiguous module retained a pattern callback"
        filtered = gate.replace("handling = skip", "filter_index = 42")
        partner = """[ShaderRegexPartner]
shader_model = vs_5_0
if ps == 42
    handling = skip
endif
"""
        filtered_gate = filtered + partner
        assert render(filtered_gate, filtered_gate) == skipped
        assert render(filtered_gate, filtered_gate, late_entry=True) == main_picture
        fallback = filtered + """[ShaderRegexFallback]
shader_model = ps_5_0
filter_index = 7
[ShaderRegexFallback.Pattern]
dcl_output o0
""" + partner.replace("ps == 42", "ps == 7")
        assert render(fallback, fallback) == main_picture
        assert render(fallback, fallback, late_entry=True) == skipped

        shutil.copyfile(Path(corpus) / "ubo-shifted.spirv", root / "ubo16.spv")
        shutil.copyfile(root / "ubo16.spv", root / "ps.spv")
        shifted = render(original, original)
        shutil.copyfile(Path(corpus) / "ubo-base.spirv", root / "ps.spv")
        unshifted = render(original, original)
        assert shifted != unshifted
        selector = f"match_fingerprint = {token}\nhash = {fnv64((root / 'ps.spv').read_bytes())}\n"
        skip = "[FingerprintOverrideBuffer]\n" + selector + "handling = skip\n"
        assert render(skip, skip) == skipped
        move = "[FingerprintFixBuffer]\n" + selector + "replace_spirv = ubo16.spv\n"
        moved = render(move, move)
        print("original, shifted, replacement:", unshifted, shifted, moved)
        assert moved == unshifted, "accepted incompatible uniform offsets"


if __name__ == "__main__":
    main(*sys.argv[1:])
