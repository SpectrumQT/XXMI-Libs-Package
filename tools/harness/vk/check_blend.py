from pathlib import Path
import subprocess


ini = Path("Mods/test.ini")
original = ini.read_bytes()
draw = "drawindexedinstanced = 3, INSTANCE_COUNT, 0, 0, FIRST_INSTANCE"
setup = """[ShaderRegexCheck]
shader_model = vs_5_0
CheckTextureOverride = ib

[ResourceVB]
type = Buffer
stride = 32
filename = tri_vb.buf

[ResourceIB]
type = Buffer
format = R16_UINT
filename = tri_ib.buf

[TextureOverrideMesh]
hash = f9cebfae
match_index_count = 6
handling = skip
vb0 = ref ResourceVB
ib = ref ResourceIB
"""


def picture(commands, *args, shaders="", seconds=0):
    ini.write_text(setup + commands + "\n" + shaders)
    output = subprocess.check_output(
        ["./harness.exe", "--pool", "--frames", "12", "--min-seconds", str(seconds), *args],
        text=True, timeout=60,
    )
    return [tuple(map(int, line.split()[1:4])) for line in output.splitlines()
            if line.startswith(("middle:", "corner:"))]


def blend(name, rgb):
    return f"""
[CustomShader{name}]
blend = ADD BLEND_FACTOR INV_BLEND_FACTOR
blend_factor[0] = {rgb[0]}
blend_factor[1] = {rgb[1]}
blend_factor[2] = {rgb[2]}
blend_factor[3] = 1
{draw}
"""


def check(actual, factors, source):
    assert len(actual) == 2
    for src, dst, pixel in zip(source, background, actual):
        for s, d, value, weights in zip(src, dst, pixel, zip(*factors)):
            expected = d
            for weight in weights:
                expected = round(s * weight + expected * (1 - weight))
            assert abs(expected - value) <= 1, (factors, src, dst, pixel, expected)


try:
    opaque = picture(draw)
    background = picture("")
    assert len(opaque) == len(background) == 2 and opaque != background
    for value in (0, 0.5, 1):
        rgb = (value,) * 3
        check(picture("run = CustomShaderBlend", shaders=blend("Blend", rgb)), [rgb], opaque)

    masked = f"""
[CustomShaderMasked]
mask = 1
{draw}
"""
    # The harness reads BGRA, so a red-only write changes the third byte.
    check(picture("run = CustomShaderMasked", shaders=masked), [(0, 0, 1)], opaque)

    half = blend("Half", (0.5,) * 3)
    for option in ("--compatible-pass", "--unused-blend"):
        check(picture("run = CustomShaderHalf", option, shaders=half), [(0.5,) * 3], opaque)

    merged = f"""
[CustomShaderMerge]
blend_state_merge = true
blend_factor[0] = 0.5
{draw}
"""
    check(picture("run = CustomShaderMerge", "--dynamic-blend", shaders=merged),
          [(0, 0, 0.5)], opaque)
    outer = """
[CustomShaderOuter]
blend_state_merge = true
blend = ADD BLEND_FACTOR INV_BLEND_FACTOR
blend_factor[0] = 1
blend_factor[1] = 0.5
blend_factor[2] = 0.5
run = CustomShaderMerge
"""
    check(picture("run = CustomShaderOuter", "--red-only", shaders=outer + merged),
          [(0, 0, 0.5)], opaque)

    first, second = (0.2, 0.5, 0.8), (0.5, 0.8, 0.2)
    shaders = blend("First", first) + blend("Second", second)
    commands = "run = CustomShaderFirst\nrun = CustomShaderSecond"
    # The dynamic game pipeline preserves the destination.
    check(picture(commands, shaders=shaders), [first[::-1], second[::-1]], opaque)
    check(picture(commands, "--dynamic-blend", "--tail", shaders=shaders),
          [first[::-1], second[::-1]], opaque)
    assert picture(commands + "\n" + draw, shaders=shaders) == opaque
    keep = f"""
[CustomShaderKeep]
blend = ADD ZERO ONE
{draw}
"""
    mixed = commands + "\nrun = CustomShaderKeep"
    check(picture(mixed, "--extra-target", shaders=shaders + keep), [first[::-1], second[::-1]], opaque)
    patch = r"""
[ShaderRegexSwap]
shader_model = ps_5_0
temps = swapped

[ShaderRegexSwap.SpirvPattern]
OpStore %zz_out_loc0 (?<value>%\d+)

[ShaderRegexSwap.SpirvPattern.Replace]
${swapped} = OpVectorShuffle %zz_v4float ${value} ${value} 2 1 0 3\n
OpStore %zz_out_loc0 ${swapped}
"""
    swapped = [pixel[::-1] for pixel in opaque]
    check(picture(mixed, seconds=1, shaders=shaders + keep + patch),
          [first[::-1], second[::-1]], swapped)
    print("blend: OK")
finally:
    ini.write_bytes(original)
