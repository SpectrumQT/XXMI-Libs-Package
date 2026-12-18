"""Check rejected draws, depth-sorted capture and subsequent game rendering."""
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
run = Path(sys.argv[1]).resolve()


def render(root, *args, meshes=4):
    subprocess.run([root / "harness.exe", "frames=8", f"meshes={meshes}", "passes=1", "gpu-debug",
                    "dump=result.bmp", *args], cwd=root, check=True, timeout=60)
    data = (root / "result.bmp").read_bytes()
    pixels = data[struct.unpack_from("<I", data, 10)[0]:]
    assert len(pixels) == 640 * 360 * 4
    return pixels


with tempfile.TemporaryDirectory(dir=here / "bin") as folder:
    root = Path(folder)
    for name in ("harness.exe", "d3dx.ini", "d3d11.dll", "d3dcompiler_47.dll",
                 "dxcompiler.dll", "dxil.dll", "SPIRV-Tools-shared.dll"):
        shutil.copyfile(run / name, root / name)
    mods = root / "Mods"
    mods.mkdir()
    plain = render(root)
    for name in ("rejected-output.ini", "rejected-output.hlsl", "game-targets.hlsl", "layer-quad.hlsl"):
        shutil.copyfile(here / "case" / name, mods / name)
    assert render(root) == plain, "rejected draw changed the game target or suppressed a later draw"
    print("rejected-output: OK")
    pixels = render(root, "layers", meshes=1)
    assert all(pixels[i:i+3] == b"\x00\xff\xff" for i in range(0, len(pixels), 4)), "full UAV retry failed"
    print("retry-output: OK")
    (mods / "rejected-output.ini").unlink()
    shutil.copyfile(here / "case" / "vs-only.ini", mods / "vs-only.ini")
    for args in ((), ("stream",)):
        pixels = render(root, "layers", *args, meshes=1)
        colors = {pixels[i:i+3] for i in range(0, len(pixels), 4)}
        assert colors == {bytes(3), b"\xff\x00\xff"}, "expected indexed lines over the inherited pixel shader output"
        # The game VS spans half the screen and the custom VS spans the full width.
        for edge in (320, 640):
            assert any(pixels[(180*640+x)*4] for x in range(edge-1, min(edge+1, 640))), (args, edge)
        print("vs-only and indexed lines", *args, "OK")
    (mods / "vs-only.ini").unlink()
    for name in ("layers.ini", "layer-mask.hlsl", "layer-composite.hlsl"):
        shutil.copyfile(here / "case" / name, mods / name)
    for args in (("layers",), ("layers", "stream"), ("layers", "dxil"), ("layers", "dxil", "stream"), ("layers-d24",)):
        meshes = 2 if "stream" in args else 1
        pixels = render(root, *args, meshes=meshes)
        # Alpha 0.5 over the occluder and the clear color, then an opaque strip.
        background = (108, 108, 19) if meshes == 1 else (149, 149, 10)
        for left, right, rgb in ((0, 320, (159, 0, 128)), (320, 560, background), (560, 640, (255, 0, 0))):
            colors = {pixels[i:i+3][::-1] for y in range(360)
                      for i in range((640*y + left)*4, (640*y + right)*4, 4)}
            for actual in colors:
                assert all(abs(a-b) <= 1 for a, b in zip(actual, rgb)), (args, left, tuple(actual), rgb)
        print(*args, "OK")
