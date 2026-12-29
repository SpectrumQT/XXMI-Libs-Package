"""Build a labelled shader corpus and replay the exact-hash / pattern baseline."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile

from check import execute, fnv64, text


# A negative for the map family can still satisfy the old declaration pattern.
# Keep the intended role independent of what either matcher happens to accept.
CASES = (
    ("day", "mapPS", None, "map", "reference"),
    ("update", "mapPS", "UPDATE", "map", "evaluation"),
    ("night", "mapPS", "NIGHT", "map", "training"),
    ("partial", "mapPS", "PARTIAL", "partial-output", "training"),
    ("discard", "mapPS", "OTHER_PASS", "cutout", "evaluation"),
    ("music", "musicPS", None, "music", "reference"),
    ("load", "loadPS", None, "load", "compatibility"),
    ("masked", "musicPS", "OTHER_PASS", "masked-ui", "evaluation"),
    ("effect", "effectPS", None, "effect", "evaluation"),
    ("prop", "propVS", None, "static", "reference"),
    ("precise", "propVS", "PRECISE", "precise", "evaluation"),
    ("instance", "propVS", "INSTANCED", "instanced", "evaluation"),
)

GBUFFER = r"""[ShaderRegexMap]
shader_model = ps_4_0 ps_5_0
handling = skip

[ShaderRegexMap.Pattern]
dcl_output o1\.xyzw\n
dcl_output o2\.xyzw\n
dcl_output o3\.xyzw\n
"""


def compile_cases(output, fxc, dxc, spirv_fixtures):
    records = []
    for fmt in ("dxbc", "dxil", "spirv"):
        cases = list(CASES)
        cases.append(("interleaved", "splitPS", "INTERLEAVE", "split", "compatibility"))
        for name in ("gather", "slice", "lod", "offset", "offsetOrder", "reads"):
            cases.extend((f"{name}-{i}", name + "PS", f"VARIANT={i}", name, "compatibility") for i in (0, 1))
        if fmt == "dxbc":
            cases.extend((f"precision-{i}", "precisionPS", f"INTERMEDIATE={typ}", "precision", "compatibility")
                         for i, typ in enumerate(("float4", "min16float4")))
        if fmt == "dxil":
            cases.extend((f"cubeOffset-{i}", "cubeOffsetPS", f"VARIANT={i}", "cubeOffset", "compatibility")
                         for i in (0, 1))
        for row in (0, 1):
            cases.append((f"row-{row}", "rowCS", f"ROW={row}", "row", "compatibility"))
            if fmt == "dxbc":
                cases.append((f"long-{row}", "longPS", f"ROW={row}", "long", "compatibility"))
        for stage in ("CS", "GS", "HS", "DS"):
            cases.append((stage.lower(), "stage" + stage, "COMPUTE" if stage == "CS" else None,
                          stage, "compatibility"))
        for name, entry, variant in (
                ("quad", "quadVS", "FLIP"), ("plain", "plainPS", "SWAP"),
                ("plain-vertex", "plainVS", None), ("cut", "cutPS", "HIGH_THRESHOLD"),
                ("split", "splitPS", "REVERSE"), ("weightedLoads", "weightedLoadsPS", "SWAP"),
                ("product", "productPS", "REGROUP")):
            cases.append((name, entry, None, name, "compatibility"))
            if variant:
                cases.append((name + "-variant", entry, variant, name, "compatibility"))
        cases.append(("layers", "layersPS", None, "layers", "compatibility"))
        cases.append(("quad-default", "quadVS", "OTHER_DEFAULT", "quad", "compatibility"))
        cases.append(("cut-uv", "cutPS", "OTHER_UV", "cut", "compatibility"))
        cases.append(("cut-color", "cutPS", "OTHER_COLOR", "cut", "compatibility"))
        cases.append(("filtered", "layersPS", "BOTH_FILTERED", "filtered", "compatibility"))
        cases.extend((f"atlas-{n}", "atlasPS", f"COLUMNS={n}", "atlas", "compatibility") for n in (4, 6))
        cases.extend((f"blur-{axis}", "blurPS", f"AXIS={axis}", "blur", "compatibility") for axis in ("xy", "yx"))
        cases.extend((f"tint-{n}", "tintPS", f"TINT={n}", "tint", "compatibility") for n in ("0.5", "0.75"))
        if fmt == "spirv":
            cases.append(("sync", "syncCS", "SYNC", "sync", "compatibility"))
        if fmt != "spirv":
            cases.append(("clipDistance", "clipDistancePS", None, "clipDistance", "compatibility"))
            cases.append(("clipDistance-variant", "clipDistancePS", "SWAP", "clipDistance", "compatibility"))
            cases.extend((f"color-{n}", "mapPS", f"COLOR_SCALE={n}", "map", "compatibility") for n in ("0.5", "0.75"))
            cases.append(("split-alpha", "splitPS", "ALPHA_TEST", "split", "compatibility"))
            cases.append(("packed", "packedPS", None, "packed", "compatibility"))
            cases.append(("other-light", "mapPS", "OTHER_LIGHT", "other-light", "compatibility"))
            cases.append(("other-mask", "musicPS", "OTHER_MASK", "other-mask", "compatibility"))
            cases.append(("dispatch", "dispatchCS", "DISPATCH", "dispatch", "compatibility"))
            cases.append(("shifted", "musicPS", "SHIFTED", "music", "compatibility"))
            cases.append(("triangle", "triangleVS", None, "triangle", "compatibility"))
            cases.extend((f"channel-{c}", "channelPS", f"CHANNEL={c}", "channel", "compatibility") for c in "rg")
            cases.extend((f"msaa{n}", "msaaPS", f"MSAA={n}", "msaa", "compatibility") for n in (2, 4))
        if fmt == "dxil":
            cases.append(("dimensions", "dimensionsCS", "DIMENSIONS", "dimensions", "compatibility"))
            cases.extend((name, "mixedCS", "DIMENSIONS", "mixed", "compatibility")
                         for name in ("mixed", "mixed66"))
            cases.append(("lookup", "lookupPS", "LOOKUP", "lookup", "compatibility"))
            cases.append(("raw", "fetchVS", "RAW_VS", "raw", "compatibility"))
            cases.extend((name, "storagePS", f"STORAGE={mode}", "storage", "compatibility")
                         for mode, name in enumerate(("storage", "counter", "ordered", "coherent")))
        for name, entry, define, family, split in cases:
            stage = entry[-2:].lower()
            profile = stage + ("_5_0" if fmt == "dxbc" else "_6_0")
            if name == "mixed66":
                profile = "cs_6_6"
            args = [fxc if fmt == "dxbc" else dxc, "-nologo", "-O3", "-T", profile, "-E", entry]
            if define:
                args += ["-D", define]
            if fmt == "spirv":
                args += ["-spirv"]
            if entry == "syncCS":
                args.append("-fspv-entrypoint-name=main")
            variants = [(name, split, [])]
            if entry.startswith("stage"):
                variants.append((name + "-variant", split, ["-D", "VARIANT"]))
            if name == "dispatch":
                variants.append(("dispatch-fix", split, ["-D", "REPLACE"]))
                variants.append(("dispatch-incompatible", split, ["-D", "REPLACE", "-D", "WIDE"]))
            if name == "atlas-4":
                variants.append(("atlas-opacity", split, ["-D", "OTHER_OPACITY"]))
            if name == "music" and fmt == "spirv":
                variants.append(("secondary", "compatibility", ["-D", "SECONDARY"]))
            if name == "instance" and fmt == "spirv":
                variants.append(("vertex-index", "compatibility", ["-D", "VERTEX_INDEX"]))
            if name == "load":
                variants.extend([("uint-load", split, ["-D", "UINT_LOAD"]),
                                 ("flat", split, ["-D", "INTERPOLATION=nointerpolation"])])
                if fmt == "dxbc":
                    variants.append(("linear-blue", split, ["-D", "BLUE"]))
                    variants.append(("flat-blue", split, ["-D", "INTERPOLATION=nointerpolation", "-D", "BLUE"]))
            if fmt != "spirv" and name == "day":
                variants.append(("early", "compatibility", ["-D", "EARLY"]))
                variants.append(("coverage", "compatibility", ["-D", "COVERAGE=SV_Coverage"]))
                variants.append(("inner-coverage", "compatibility", ["-D", "COVERAGE=SV_InnerCoverage"]))
                if fmt == "dxil":
                    variants.append(("sample", "compatibility", ["-D", "SAMPLE_INDEX"]))
            if name == "music":
                variants.append(("comparison", "compatibility", ["-D", "COMPARISON"]))
            if fmt == "dxbc" and name == "day":
                variants.append(("stripped", "evaluation", ["-Qstrip_reflect"]))
            for variant, subset, flags in variants:
                path = output / f"{variant}.{fmt}"
                if fmt == "spirv" and spirv_fixtures:
                    shutil.copyfile(spirv_fixtures / path.name, path)
                else:
                    source = "stages.hlsl" if entry.startswith("stage") or entry in ("dispatchCS", "syncCS") else "fingerprint.hlsl"
                    subprocess.run([*args, *flags, "-Fo", path, Path(__file__).with_name(source)],
                                   check=True, stdout=subprocess.DEVNULL)
                records.append(dict(file=path.name, format=fmt, stage=stage,
                                    entry=("main" if entry == "syncCS" else entry) if fmt == "spirv" else None,
                                    hash=fnv64(path.read_bytes()), family=family,
                                    split=subset))
    for variant, flags in (
        ("ssbo-runtime", ["-DOFFSET=0", "-DCOUNT="]), ("ssbo-offset", ["-DOFFSET=16", "-DCOUNT="]),
        ("ssbo-one", ["-DOFFSET=0", "-DCOUNT=1"]), ("ssbo-four", ["-DOFFSET=0", "-DCOUNT=4"]),
        ("ssbo-vec3", ["-DOFFSET=0", "-DCOUNT=1", "-DTHREE"]),
        ("ubo-column", ["-DMAJOR=column_major"]), ("ubo-row", ["-DMAJOR=row_major"]),
        ("ubo-base", ["-DUNIFORM_OFFSET=0"]), ("ubo-shifted", ["-DUNIFORM_OFFSET=16"]),
    ):
        path = output / f"{variant}.spirv"
        if spirv_fixtures:
            shutil.copyfile(spirv_fixtures / path.name, path)
        else:
            subprocess.run(["glslangValidator", "-V", *flags, "-o", path,
                            Path(__file__).with_name("fingerprint.frag")], check=True, stdout=subprocess.DEVNULL)
        records.append(dict(file=path.name, format="spirv", stage="ps", entry="main",
                            hash=fnv64(path.read_bytes()), family=variant.partition("-")[0], split="compatibility"))
    return records


def render(exe, dll, shaders, rule, api="dx11", replacements=(), *, reload_fixes=False):
    with tempfile.TemporaryDirectory() as temp:
        root = Path(temp)
        shutil.copyfile(dll, root / "d3d11.dll")
        for name in ("dxcompiler.dll", "dxil.dll"):
            shutil.copyfile(dll.with_name(name), root / name)
        if reload_fixes:
            (root / "ShaderFixes").mkdir()
        text(root / "d3dx.ini", f"""[Loader]
target = {exe.name}
require_admin = false
[System]
skip_early_includes_load = {int(api.endswith("-early"))}
check_foreground_window = 0
[Hunting]
hunting = {2 if reload_fixes else 0}
reload_fixes = {"NO_VK_F22" if reload_fixes else "VK_F10"}
reload_config = {"NO_VK_F22" if api.endswith("-reload") else "VK_F10"}
[Include]
include_recursive = Mods
[Rendering]
override_directory = ShaderFixes
extended_rendering = true
shader_hash = {"bytecode" if api.startswith("dx11-collision") else "3dmigoto"}
shader_regex_background = 0
""")
        text(root / "Mods" / "case.ini", rule)
        for file in replacements:
            shutil.copyfile(file, root / "Mods" / file.name)
        try:
            return json.loads(execute(exe, [api, root / "d3d11.dll", shaders], root))
        except RuntimeError as error:
            raise RuntimeError((root / "stderr.log").read_text(errors="replace")) from error


def baseline(output, exe, dll):
    day = fnv64((output / "day.dxbc").read_bytes())
    exact = f"[ShaderOverrideMap]\nhash = {day}\nhandling = skip\n"
    observations = {}
    with tempfile.TemporaryDirectory() as temp:
        shaders = Path(temp)
        execute(exe, ["compile", shaders], shaders)
        for name in ("day", "stripped", "update", "night", "partial", "discard"):
            shutil.copyfile(output / f"{name}.dxbc", shaders / "ps.bin")
            pixels = {key: render(exe, dll, shaders, rule)
                      for key, rule in (("original", ""), ("hash", exact), ("regex", GBUFFER))}
            if pixels["original"]["black"] == 256:
                raise AssertionError(f"{name}: original draw cannot be distinguished from a skip")
            for key, skip in (("hash", name == "day"), ("regex", name != "partial")):
                expected = dict(red=0, green=0, black=256, other=0) if skip else pixels["original"]
                if pixels[key] != expected:
                    raise AssertionError(f"{name}/{key}: expected {expected}, got {pixels[key]}")
            observations[name] = pixels
    return observations


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--exe", required=True, type=Path)
    parser.add_argument("--dll", required=True, type=Path)
    parser.add_argument("--fxc", default="fxc")
    parser.add_argument("--dxc", default="dxc")
    parser.add_argument("--spirv-fixtures", type=Path, help="use precompiled SPIR-V with the Windows SDK DXC")
    options = parser.parse_args()
    options.output.mkdir(parents=True, exist_ok=False)
    cases = compile_cases(options.output, options.fxc, options.dxc, options.spirv_fixtures)
    pixels = baseline(options.output, options.exe.resolve(), options.dll.resolve())
    text(options.output / "cases.json", json.dumps(
        dict(source="synthetic", dll_sha256=hashlib.sha256(options.dll.read_bytes()).hexdigest(),
             shaders=cases, dx11=pixels), indent=2))
    print(f"PASS: {len(cases)} shaders, {len(pixels)} DX11 baseline comparisons")
