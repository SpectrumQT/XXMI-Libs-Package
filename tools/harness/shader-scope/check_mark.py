"""Check shader hunting with the built dx12 and vk harnesses and Release DLL."""
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

from check import execute, fnv64


harness = Path(__file__).resolve().parents[1]
release = harness.parents[1] / "x64" / "Release"
for mode in sys.argv[1:] or ("dxbc", "dxil", "native", "d3d12"):
    vulkan = mode in ("native", "d3d12")
    source = harness / ("vk" if vulkan else "dx12") / "bin"
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        (root / "Mods").mkdir()
        for file in ("d3d11.dll", "d3dcompiler_47.dll", "dxcompiler.dll", "dxil.dll", "SPIRV-Tools-shared.dll"):
            shutil.copyfile(release / file, root / file)
        exe = root / "harness.exe"
        shutil.copyfile(source / exe.name, exe)
        for shader in source.glob("*.spv"):
            shutil.copyfile(shader, root / shader.name)

        # Each reload re-arms the non-repeating mark key after the first draws.
        # Inverted bindings need no global key events or clipboard access.
        settings = ["Loader.target=harness.exe", "Loader.require_admin=false", "System.check_foreground_window=0",
                    "Hunting.hunting=1", "Hunting.marking_actions=hlsl asm regex", "Hunting.reload_config=NO_VK_F22",
                    "Hunting.next_pixelshader=NO_VK_F24", "Hunting.mark_pixelshader=NO_VK_F23"]
        if vulkan:
            settings.extend([f"Rendering.vk_backend={mode}", "Hunting.next_computeshader=NO_VK_F24",
                             "Hunting.mark_computeshader=NO_VK_F23"])
        make_ini = [sys.executable, harness / "common" / "make_ini.py"]
        subprocess.run([*make_ini, root / ("next.ini" if vulkan else "d3dx.ini"), *settings], check=True)
        args = (["--compute", "--frames", "10", "--min-seconds", "0"] if vulkan else
                ["warmup=2", "frames=10", "meshes=8", "passes=1"])
        if mode == "dxil":
            args.append("dxil")
        if vulkan:
            # The compute pipeline outlives its module and the original configuration.
            subprocess.run([*make_ini, root / "d3dx.ini", *settings, "Hunting.hunting=0"], check=True)
            execute(exe, [*args, "--switch-ini"], root)
        else:
            execute(exe, args, root)
        fixes = root / "ShaderFixes"
        if vulkan:
            for stage, entry in (("cs", b"GLCompute"), ("ps", b"Fragment")):
                original = (root / f"{stage}.spv").read_bytes()
                binary = fixes / f"{fnv64(original)}-{stage}.spv"
                if not binary.exists() or binary.read_bytes() != original:
                    raise AssertionError(f"{mode}: missing or incorrect original {binary.name}")
                assembly = binary.with_suffix(".spvasm")
                if b"OpEntryPoint " + entry not in assembly.read_bytes():
                    raise AssertionError(f"{mode}: invalid disassembly in {assembly.name}")
        else:
            binary = next(fixes.glob(f"*-ps.{mode}"), None)
            if not binary or binary.stem != fnv64(binary.read_bytes()) + "-ps":
                raise AssertionError(f"{mode}: missing or incorrect marked pixel shader")
            if mode == "dxbc":
                assembly = fixes / (binary.stem + "_replace.txt")
                if b"SV_Target" not in assembly.read_bytes():
                    raise AssertionError("Missing DXBC pixel shader HLSL")
            else:
                assembly = binary.with_suffix(".dxil.asm")
                if b"dx.op.storeOutput" not in assembly.read_bytes():
                    raise AssertionError("Missing DXIL pixel shader disassembly")
        original = binary.read_bytes()
        binary.write_bytes(b"edited binary")
        assembly.write_bytes(b"edited assembly")
        execute(exe, args, root)
        if binary.read_bytes() != b"edited binary" or assembly.read_bytes() != b"edited assembly":
            raise AssertionError(f"{mode}: marking again overwrote an edited dump for {binary.stem}")
        replacement = fixes / (binary.stem + "_replace.txt")
        replacement.write_bytes(b"// user edit")
        binary.unlink()
        execute(exe, args, root)
        if not binary.exists() or binary.read_bytes() != original:
            raise AssertionError(f"{mode}: missing original next to {replacement.name}")
        if replacement.read_bytes() != b"// user edit":
            raise AssertionError(f"{mode}: overwrote {replacement.name}")
        print(f"{mode}: OK")
