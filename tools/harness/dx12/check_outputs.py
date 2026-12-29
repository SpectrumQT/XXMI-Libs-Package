"""Check rejected draws, depth-sorted capture and subsequent game rendering."""
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
run = Path(sys.argv[1]).resolve()


def render(root, *args, meshes=4, passes=1):
    subprocess.run([root / "harness.exe", "frames=8", f"meshes={meshes}", f"passes={passes}", "gpu-debug",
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
    target = mods / "target.ini"
    skip = """[ShaderRegexTarget]
shader_model = vs_5_0
handling = skip
"""
    target.write_text(skip)
    skipped = render(root, "layers", "full-root", meshes=1)
    (mods / "target.hlsl").write_text("""Texture1D<float4> params : register(t120);
float4 main() : SV_Target { return float4(1, params[0].x, 1, 1); }
""")
    target.write_text(skip + """ResourceTarget = ref o0
ResourceColor = copy_desc o0
clear = ResourceColor 0.0 1.0 0.0 1.0
run = CustomShaderTarget
ps-t0 = ResourceColor
run = CustomShaderDependent
ps-t0 = null

[ResourceTarget]
[ResourceColor]

[CustomShaderTarget]
ps = target.hlsl
depth_enable = false
blend = disable
run = BuiltInCommandListUnbindAllRenderTargets
o0 = set_viewport ResourceColor
drawindexed = 6, 0, 0

[CustomShaderDependent]
vs = game-targets.hlsl
ps = game-targets.hlsl
cull = none
depth_enable = false
topology = triangle_list
o0 = set_viewport ResourceTarget
draw = 3, 0
""")
    assert render(root, "layers", "rootconst", meshes=1) != skipped, "custom PS did not draw"
    assert render(root, "layers", "full-root", meshes=1) == skipped, "game PS wrote to the custom target"
    print("rejected target extension: OK")
    # The game compares the high bits of 0x42 with 0x50 and replaces only the low nibble.
    # The indexed writer is closer than the reader, so it must leave depth intact.
    indexed = """mask = 0
drawindexed = 6, 12, 0"""
    nested = f"""stencil_ref = 70
stencil_write_mask = 0x1f
run = CustomShaderQuad

[CustomShaderQuad]
depth_stencil_state_merge = 1
{indexed}"""
    independent = """vs = game-targets.hlsl
ps = target.hlsl
cull = none
topology = triangle_list
mask = 0
run = BuiltInCommandListUnbindAllRenderTargets
o0 = set_viewport ResourceTarget
oD = ref ResourceDepth
draw = 3, 0"""
    for writer, expected, width in ((indexed, 0x52, 320), (nested, 0x46, 320), (independent, 0x52, 640)):
        target.write_text(skip + f"""ResourceTarget = ref o0
ResourceDepth = ref oD
run = CustomShaderWrite
run = CustomShaderRead

[ResourceTarget]
[ResourceDepth]

[CustomShaderWrite]
depth_stencil_state_merge = 1
depth_enable = true
depth_func = greater_equal
depth_write_mask = zero
{writer}

[CustomShaderRead]
depth_stencil_state_merge = 1
stencil_enable = true
stencil_read_mask = 0xff
stencil_ref = {expected}
stencil_front = equal keep keep keep
stencil_back = equal keep keep keep
drawindexed = 6, 6, 0
""")
        for args in ((), ("stream",)):
            pixels = render(root, "layers-stencil", *args, meshes=1)
            row = b"\x00\x00\x40\xff" * width + skipped[:4] * (640 - width)
            assert pixels == row * 360, (args, expected, width, "stencil write or test")
            print("depth/stencil merge", *args, hex(expected), width, "OK")
    target.write_text(skip + """run = CustomShaderOffscreen
drawindexed = 6, 6, 0

[ResourceDepth]
type = Texture2D
format = D32_FLOAT
bind_flags = depth_stencil
width = 64
height = 64
mips = 1
msaa = 1
array = 1

[CustomShaderOffscreen]
vs = game-targets.hlsl
ps = target.hlsl
depth_stencil_state_merge = 1
depth_enable = true
topology = triangle_list
run = BuiltInCommandListUnbindAllRenderTargets
oD = set_viewport ResourceDepth
draw = 3, 0
""")
    pixels = render(root, "layers-pass", meshes=1)
    assert pixels == b"\x00\x00\x40\xff" * 640 * 360, "rejected offscreen draw suppressed the next draw in a render pass"
    subprocess.run([sys.executable, here.parent / "common" / "make_ini.py", root / "d3dx.ini",
                    "System.check_foreground_window=0", "Logging.spike_log_threshold=0.001"], check=True)
    writer = "drawindexed = 6, 12, 0"
    for setup, operation, expect_reuse in (
        ("", writer, False),
        (writer, "run = CustomShaderReadOnly", True),
        (writer, "clear = ResourceDepth depth 1.0", False),
    ):
        target.write_text(skip + f"""{setup}
ResourceDepth = copy oD
{operation}
ResourceDepth = copy oD
ResourceTarget = ref o0
ps-t0 = ResourceDepth
run = CustomShaderShowDepth
ps-t0 = null

[ResourceDepth]
bind_flags = depth_stencil shader_resource
[ResourceTarget]

[CustomShaderReadOnly]
depth_stencil_state_merge = 1
depth_enable = true
depth_write_mask = zero
drawindexed = 6, 0, 0

[CustomShaderShowDepth]
vs = game-targets.hlsl
ps = game-targets.hlsl
depth_enable = false
cull = none
topology = triangle_list
run = BuiltInCommandListUnbindAllRenderTargets
o0 = set_viewport ResourceTarget
draw = 3, 0
""")
        pixels = render(root, "layers", meshes=1)
        red = pixels[2::4]
        for y in range(360):
            row = red[y*640:(y+1)*640]
            assert set(row[:320]) <= {127, 128} and not any(row[320:]), (operation, y, "stale depth")
        log = (root / "d3d11_spike_log.txt").read_text(encoding="utf-8-sig")
        reused = re.findall(r"D3D12 depth copies reused (\d+)", log)
        # Eight presents give seven measured intervals. Zero counters are omitted.
        expected = ["1"] * 7 if expect_reuse else []
        assert reused == expected, (operation, "depth copies reused", reused)
        print("depth copy after", operation, "OK")
    shutil.copyfile(run / "d3dx.ini", root / "d3dx.ini")
    target.unlink()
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
        if args == ("layers",):
            reference = pixels
    for passes, args in ((1, ()), (2, ("dxil",)), (2, ("dxil", "stream", "side", "warmup=2"))):
        pixels = render(root, "layers-delay", *args, meshes=2 // passes, passes=passes)
        assert pixels == reference, (args, passes, "delayed composite or following game draw changed")
        print("delayed layers", *args, passes, "lists OK")
    pixels = render(root, "layers-late-wait", "dxil", "stream", "side", "warmup=2", meshes=1, passes=2)
    for x, rgb in ((160, (127, 0, 255)), (440, (25, 25, 38)), (600, (255, 0, 0))):
        offset = (640 * 180 + x) * 4
        assert all(abs(a-b) <= 1 for a, b in zip(pixels[offset:offset+3][::-1], rgb)), (x, "unproven wait")
    print("delayed layers without a wait at record time OK")
