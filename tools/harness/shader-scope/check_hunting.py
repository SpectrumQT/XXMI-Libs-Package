"""Exercise hunting on real draws without sending input to the desktop."""
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

from check import execute

harness = Path(__file__).resolve().parents[1]
release = Path(os.environ.get("XXMI_HARNESS_RELEASE", harness.parents[1] / "x64" / "Release"))


def run(root, mode, selection, marking="skip"):
    vulkan = mode in ("native", "d3d12")
    source = harness / ("vk" if vulkan else "dx12") / "bin"
    root.mkdir()
    (root / "Mods").mkdir()
    for name in ("d3d11.dll", "d3dcompiler_47.dll", "dxcompiler.dll", "dxil.dll", "SPIRV-Tools-shared.dll"):
        shutil.copyfile(release / name, root / name)
    exe = root / "harness.exe"
    key = "XXMI_VK_HARNESS" if vulkan else "XXMI_DX12_HARNESS"
    shutil.copyfile(os.environ.get(key, source / exe.name), exe)
    for shader in source.glob("*.spv"):
        shutil.copyfile(shader, root / shader.name)

    settings = ["Loader.target=harness.exe", "Loader.require_admin=false", "System.check_foreground_window=0",
                "Hunting.hunting=1", "Hunting.repeat_rate=1", f"Hunting.marking_mode={marking}"]
    if selection in ("log", "capture", "hold"):
        # A startup reload re-arms the inverted capture key.
        settings.append("System.config_initialization_delay=-1")
    if selection == "log":
        settings.extend(["Hunting.analyse_frame=NO_VK_F24", "Hunting.capture_shader_fingerprints=1",
                         "Hunting.analyse_options="])
    elif selection == "capture":
        settings.extend(["Hunting.analyse_frame=NO_VK_F24", "Hunting.capture_shader_fingerprints=1",
                         "Hunting.analyse_options=dump_rt dump_tex dump_cb dump_vb dump_ib buf txt dds"])
    elif selection == "hold":
        settings.extend(["Hunting.analyse_frame=NO_VK_F24", "Hunting.analyse_options=hold dump_tex dds"])
    elif selection:
        # Reload to re-arm the inverted selection key after the first draws.
        settings.extend(["Hunting.reload_config=NO_VK_F19", f"Hunting.next_{selection}=NO_VK_F22"])
        if marking == "pink":
            settings.extend(["Hunting.mark_indexbuffer=NO_VK_F18", "Hunting.marking_actions=mono_snapshot"])
    if vulkan:
        settings.extend([f"Rendering.vk_backend={mode}", "Rendering.track_region_hashes=1"])
    subprocess.run([sys.executable, harness / "common" / "make_ini.py", root / "d3dx.ini", *settings], check=True)
    args = (["--frames", "12", "--min-seconds", "0", "--draws", "4", "--compute"] if vulkan else
            ["warmup=2", "frames=12", "meshes=8", "passes=1", "dump=image.bmp"])
    if selection == "hold":
        execute(exe, ["warmup=2", "frames=6", "meshes=42", "draw-from=41", "passes=1", "animated-rt"], root)
        folder, = root.glob("FrameAnalysis/FrameAnalysis-*")
        red = [path.read_bytes()[148] for path in sorted(folder.glob("*.000001-ps-t0*.dds"))]
        if len(red) < 3 or set(red) != {0, 255} or any(a == b for a, b in zip(red, red[1:])):
            raise AssertionError(f"hold did not preserve alternating texture colors: {red}")
        return
    if mode == "dxil":
        args.append("dxil")
    output = execute(exe, args, root)
    if selection in ("capture", "log"):
        check_capture(root, vulkan, selection == "log")
    if marking == "pink" and not any(path.read_bytes().startswith(b"\xff\xd8") for path in root.rglob("*-ib.jpg")):
        raise AssertionError(f"{mode}: marking the highlighted mesh did not save a JPEG")
    return next(line.split()[-1] for line in output.splitlines() if line.startswith(b"picture checksum"))


def check_capture(root, vulkan, log_only):
    captures = list(root.glob("FrameAnalysis/FrameAnalysis-*"))
    if len(captures) != 1:
        raise AssertionError(f"expected one frame analysis, got {len(captures)}")
    folder, = captures
    first = "000002" if vulkan else "000001"
    if vulkan:
        log = (folder / "log.txt").read_text()
        assert "Dispatch(ThreadGroupCountX:1, ThreadGroupCountY:1, ThreadGroupCountZ:1)" in log
        assert f"{first} DrawIndexedInstanced(" in log, "capture lost the draw following Dispatch"
    draws = [row.split("\t") for row in (folder / "shader-draws.tsv").read_text().splitlines()]
    stages = {}
    for _, _, draw, stage, record_id in draws:
        if int(draw) != int(first):
            continue
        record = json.loads((folder / f"shader-{record_id}.sfc").read_bytes())
        assert bool(record["entry"]) == vulkan
        if vulkan and stage == "vs":
            semantics = {field["semantic"] for field in record["features"]["outputs"]}
            assert {"sv_position", "psize", "sv_clipdistance", "sv_culldistance"} <= semantics, semantics
        stages[stage] = record["hash"]
    assert {"vs", "ps"} <= stages.keys(), stages
    if log_only:
        assert not list(folder.glob("*.buf")) and not list(folder.glob("*.dds"))
        return
    original, = folder.glob(f"{first}-ib=*-vs=*.buf")
    for stage, shader_hash in stages.items():
        assert f"-{stage}={shader_hash:016x}" in original.name, (stage, original.name)

    def read(binding, extension):
        path, = folder.glob(f"{first}-{binding}*-vs=*.{extension}")
        return path.read_bytes()

    indices = (0, 1, 2, 0, 2, 3) if vulkan else (0, 1, 2, 2, 1, 3)
    ib = read("ib=", "buf")
    assert len(ib) == (12 if vulkan else 72) and struct.unpack_from("<6H", ib) == indices
    assert b"topology: trianglelist" in read("ib=", "txt")
    assert len(read("vb0=", "buf")) == (128 if vulkan else 288)
    assert (b"vertex count: 4" if vulkan else b"vertex count: 24") in read("vb0=", "txt")
    constants = read("vs-cb0", "buf")
    assert abs(struct.unpack_from("<f", constants)[0] - (1.0 if vulkan else -0.95)) < 1e-6
    texture = read("ps-t0=", "dds")
    assert texture.startswith(b"DDS ")
    assert struct.unpack_from("<II", texture, 12) == ((2, 2) if vulkan else (64, 64))
    pixels = texture[148:]
    if vulkan:
        assert pixels == b"\xff" * 16
        storage, = folder.glob(f"{first}-vs-t0*-vs=*.txt")
        with storage.open("rb") as stream:
            assert b"buf[0].x: 0.25" in stream.read(128)
    else:
        assert len(pixels) == 64 * 64 * 4 and pixels[2:8:4] == bytes([0, 3])
    target = read("o0", "dds")
    height, width = struct.unpack_from("<II", target, 12)
    assert len(target) == 148 + width * height * 4 and len(set(target[148:])) > 1
    if not vulkan:
        second, = folder.glob("000002-o0*-vs=*.dds")
        assert target != second.read_bytes(), "both draws returned the final render target"


for mode in sys.argv[1:] or ("native", "d3d12", "dxbc", "dxil"):
    with tempfile.TemporaryDirectory() as tmp:
        base = Path(tmp)
        run(base / "log", mode, "log")
        if mode == "dxbc":
            run(base / "hold", mode, "hold")
        images = {}
        for key, selection, marking in (
            ("base", None, "skip"), ("skip", "indexbuffer", "skip"), ("pink", "indexbuffer", "pink"),
            ("vb", "vertexbuffer", "skip"), ("capture", "capture", "skip"),
        ):
            images[key] = run(base / key, mode, selection, marking)
            print(mode, key, images[key], flush=True)
        if images["capture"] != images["base"]:
            raise AssertionError(f"{mode}: capture changed the presented image")
        if len({images["base"], images["skip"], images["pink"]}) != 3:
            raise AssertionError(f"{mode}: selection must distinguish the original, skipped and highlighted draws")
        if images["vb"] == images["base"]:
            raise AssertionError(f"{mode}: vertex buffer selection did not suppress the mesh")
