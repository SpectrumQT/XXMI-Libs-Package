"""Compare match-only vertex callbacks with unmodified and skipped draws."""
import argparse
from pathlib import Path
import shutil
import subprocess
import sys

from check import execute, text


RULE = r"""[Constants]
global $phase = 0

[ShaderRegexTransfer]
shader_model = vs_4_0
pre run = CommandListBefore
post run = CommandListAfter

[CommandListBefore]
if $phase == 0 && index_count == COUNT
    handling = skip
endif
$phase = $phase + 1

[CommandListAfter]
if $phase == 1
    $phase = 0
else
    $phase = 2
endif

[ShaderRegexTransfer.Pattern]
(?sx)
dcl_temps\h+\d+\n
mul\h+(?<a>r\d+)\.xyzw,\h+v\d+\.yyyy,\h+cb\d+\[1\]\.xyzw\n
mad[^\n]+\nmad[^\n]+\nadd\h+\k<a>\.xyzw,[^\n]+\n
mul[^\n]+\nmad[^\n]+\nmad[^\n]+\nmad\h+o\d+\.xyzw,[^\n]+\n
mov\h+o\d+\.xy,\h+v\d+\.xyxx\n
mov\h+o\d+\.xyzw,\h+l\(0,\h*0,\h*0,\h*0\)\nret
"""


def render(root, dll, api, mode, case, rule, pixel=None, occlusion=False):
    scope = Path(__file__).resolve().parent
    harness = scope.parent
    directory = root / f"{api}-{mode}-{case}"
    directory.mkdir()
    text(directory / "Mods/transfer.ini", rule)
    subprocess.run([sys.executable, harness / "common/make_ini.py", directory / "d3dx.ini",
                    "Loader.target=harness.exe", "Loader.require_admin=false", "System.check_foreground_window=0",
                    "System.skip_early_includes_load=0", "System.config_initialization_delay=0",
                    "Logging.unbuffered=1", "Logging.log_level=info"], check=True)
    for name in ("d3dcompiler_47.dll", "dxcompiler.dll", "dxil.dll", "SPIRV-Tools-shared.dll"):
        shutil.copy2(harness.parents[1] / "Dependencies" / name, directory)
    shutil.copy2(dll, directory / "d3d11.dll")
    source = directory / "transfer.hlsl"
    shader = (scope / "transfer.hlsl").read_text(encoding="utf-8")
    if pixel:
        shader = "#define DISCARD_TEST\n" + shader + pixel
        shutil.copy2(harness / "vk/case/Mods/tex_rgba.dds", directory / "Mods")
    text(source, shader)
    if api == "dxil":
        exe = shutil.copy2(harness / "dx12/bin/harness.exe", directory)
        execute(exe, ["frames=8", "meshes=70", "passes=1", "dxil", "late-pipelines", mode,
                      "dump=picture.bmp"], directory)
        return (directory / "picture.bmp").read_bytes()
    exe = shutil.copy2(harness / "vk/bin/harness.exe", directory)
    variant = ("transfer", "transfer-matrix", "transfer-uv", "transfer-output").index(mode) + 1
    for stage in ("vs", "ps"):
        subprocess.run(["dxc", "-spirv", "-fvk-b-shift", "1", "0", "-fspv-entrypoint-name=main",
                        "-E", stage, "-T", stage + "_6_0", "-D", f"TRANSFER={variant}",
                        source, "-Fo", directory / f"{stage}.spv"], check=True)
    options = ["--transfer", "--pool", "--immediate", "--frames", "30", "--min-seconds", "0.3"]
    result = execute(exe, options + (["--occlusion"] if occlusion else ["--tail"]), directory)
    prefix = b"occlusion samples" if occlusion else b"picture checksum"
    return next(line for line in result.splitlines() if line.startswith(prefix))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--dll", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--api", nargs="+", choices=("dxil", "vk"), default=("dxil", "vk"))
    args = parser.parse_args()
    root = args.output.resolve()
    root.mkdir()
    for api in args.api:
        count = 36 if api == "dxil" else 6
        rule = RULE.replace("COUNT", str(count))
        control = f"[ShaderRegexSkip]\nshader_model = vs_4_0\nif index_count == {count}\nhandling = skip\nendif\n"
        for mode in ("transfer", "transfer-matrix", "transfer-uv", "transfer-output"):
            original = render(root, args.dll, api, mode, "original", "")
            actual = render(root, args.dll, api, mode, "selected", rule)
            expected = original
            if mode == "transfer":
                expected = render(root, args.dll, api, mode, "control", control)
                if original == expected:
                    raise AssertionError(f"{api}: index-count control did not change the capture")
                disabled = render(root, args.dll, api, mode, "disabled", RULE.replace("COUNT", "1"))
                if disabled != original:
                    raise AssertionError(f"{api}: an inactive draw executed the callback")
                constants = f"""[ShaderRegexConstants]
shader_model = vs_4_0
if index_count == {count} && vs-cb1->Float(0) == 1 && vs-cb1->Uint(4) == 0 && vs-cb1->Float(60) == 1 && vs-cb1->Uint(61) == -1
    if vs-cb1->SpatialHash(0, 1, 2, 0.125) == vs-cb1->SpatialHash(5, 6, 7, 0.125) && vs-cb1->SpatialHash(0, 1, 2, 0.125) != vs-cb1->SpatialHash(4, 5, 6, 0.125)
        if vs-cb1->SpatialHash(0, 1, 2, -0.125) == -1 && vs-cb0->Float(60) == 1
            vs-cb0 = null
            if vs-cb0->Float(60) == -1 && vs-cb0->Size < 0
                handling = skip
            endif
        endif
    endif
endif
"""
                if render(root, args.dll, api, mode, "constants", constants) != expected:
                    raise AssertionError(f"{api}: constant reads, spatial cells or explicit unbinding differed")
                fixed = rule.replace(r"(?<a>r\d+)", "(?<a>r0)")
                if render(root, args.dll, api, mode, "fixed", fixed) != original:
                    raise AssertionError(f"{api}: selector depended on a synthetic temporary register")
            if actual != expected:
                raise AssertionError(f"{api}: {mode} callback capture differs from its reference")
        print(f"{api}: vertex transfer and independent matrix, UV and output controls passed")


if __name__ == "__main__":
    main()
