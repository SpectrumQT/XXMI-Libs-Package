"""Compare native materials with direct bindings on the same synthetic draws."""
import argparse
from pathlib import Path
import shutil
from statistics import median
import subprocess
import sys

from check import execute, fnv64, text


VK_TRIGGER = """[ShaderRegexMaterial]
shader_model = vs_5_0
checktextureoverride = ib

[ResourceVB]
type = Buffer
stride = 32
filename = tri_vb.buf

[ResourceIB]
type = Buffer
format = R16_UINT
filename = tri_ib.buf

[TextureOverrideRegion]
hash = f9cebfae
match_index_count = 6
handling = skip
vb0 = ref ResourceVB
ib = ref ResourceIB"""


REFERENCES = {
    "original": ("restore", "invalid", "inactive", "opaque", "reset", "zero", "clear", "threshold", "overwritten",
                 "unavailable_uv", "unavailable_target", "occupied", "max_zero", "add_zero", "migrated_inactive",
                 "bloom_missing", "bloom_masked", "bloom_reset", "profile_inactive", "profile_restore", "profile_invalid",
                 "migrated_forward_clear", "migrated_nested_clear", "profile_role_clear", "profile_collision", "profile_absent",
                 "signal_empty", "signal_clear", "signal_missing", "compat_forward_clear", "compat_fork", "compat_slot_clear"),
    "physical": ("automatic", "expression", "migrated", "retained", "migrated_discard", "migrated_layout",
                 "migrated_alias", "migrated_profile", "profile_refresh", "migrated_role", "migrated_forward",
                 "migrated_optional", "migrated_helper", "profile_role", "compat_direct", "compat_forward", "compat_role",
                 "compat_helper", "migrated_branch", "compat_wwmi_pass", "migrated_wwmi_pass", "migrated_split_pass"),
    "skip": ("cutout", "combined", "threshold_high", "bloom_missing_cutout", "profile_effect", "signal_cutout", "compat_combined"),
    "emission": ("scaled", "migrated_effect", "tint", "hue", "migrated_hsv", "migrated_slot", "bloom_primary",
                 "signal_rgb", "signal_restore", "signal_shift", "signal_buffer", "migrated_signal", "compat_effect", "compat_hsv", "compat_mask_empty",
                 "compat_wwmi_reset", "migrated_conditional_mask", "migrated_effect_branch", "migrated_effect_nested"),
    "maximum": ("migrated_blend", "compat_blend"),
    "yellow": ("signal_max",),
    "bias_reference": ("bias_layout", "migrated_bias", "bias_reset", "bias_inactive"),
    "bias_partial": ("bias_first", "migrated_bias_special"),
    "bias_discard": ("bias_pair", "bias_mixed"),
    "half": ("bloom_secondary", "signal_strength", "signal_response"),
    "color_green": ("color_shift", "color_replacement", "migrated_color", "color_keep", "compat_color"),
    "color_red": ("color_masked", "color_zero", "color_reset", "color_missing", "migrated_color_reset"),
}


def check_migration_files(converter, folder):
    folder.mkdir()
    example = b"\xef\xbb\xbf[CommandListBody]\r\nResource\\RabbitFX\\Diffuse = ref ResourceCoat\r\nrun = CommandList\\RabbitFX\\SetTextures\r\n"
    supported = folder / "coat.ini"
    unsupported = folder / "unsupported.ini"
    conflict = folder / "conflict.ini"
    backup = conflict.with_suffix(".ini.bak")
    mixed = example + b"run = CommandList\\RabbitFX\\ERun\r\n"
    supported.write_bytes(example)
    conflict.write_bytes(example)
    backup.write_bytes(b"earlier backup")
    unsupported.write_bytes(mixed)
    subprocess.run([*converter, supported], check=True, capture_output=True)
    if supported.read_bytes() != example or supported.with_suffix(".ini.bak").exists():
        raise AssertionError("preview changed the source or created a backup")
    result = subprocess.run([*converter, "--apply", folder], capture_output=True)
    if result.returncode != 1 or conflict.read_bytes() != example or backup.read_bytes() != b"earlier backup":
        raise AssertionError("migration overwrote a file with an existing backup")
    if unsupported.read_bytes() != mixed or unsupported.with_suffix(".ini.bak").exists():
        raise AssertionError("migration partially converted unsupported effects")
    missing = folder / "missing.ini"
    consumer = b"[CommandListTest]\nps-u4 = ResourceFXBuffer\nps-t17 = ResourceMap\nrun = CommandList\\RabbitFX\\Run\n"
    missing.write_bytes(consumer)
    for args in ([], ["--fx-buffer", "ResourceFXBuffer=ps-cb1[2]"]):
        result = subprocess.run([*converter, "--apply", "--source", "emission=ps-t17", *args, missing], capture_output=True)
        if result.returncode != 1 or missing.read_bytes() != consumer or missing.with_suffix(".ini.bak").exists():
            raise AssertionError("migration disconnected a glow map from its missing FX buffer producer")
    after = supported.read_bytes()
    if after == example or supported.with_suffix(".ini.bak").read_bytes() != example:
        raise AssertionError("converted file lacks an exact backup")
    subprocess.run([*converter, "--apply", supported], check=True, capture_output=True)
    if supported.read_bytes() != after:
        raise AssertionError("second migration changed the converted file")
    layout = folder / "layout.ini"
    layout.write_text("namespace = Test\n[TextureLayoutBody]\nmatch = 1\nps-t0 = diffuse\n", encoding="utf-8")
    extra = folder / "extra.ini"
    selection = b"[CommandListBody]\nResource\\RabbitFX\\RainMap = ref ResourceRain\nrun = CommandList\\RabbitFX\\SetTextures\n"
    extra.write_bytes(selection)
    result = subprocess.run([*converter, "--layout", layout, "--apply", extra], capture_output=True)
    if result.returncode != 1 or extra.read_bytes() != selection or extra.with_suffix(".ini.bak").exists():
        raise AssertionError("migration discarded a role missing from the supplied layout")
    split = folder / "split"
    split.mkdir()
    selection = split / "main.ini"
    cleanup = split / "draw.ini"
    selection.write_bytes(b"namespace = Coat\n[CommandListLights]\nResource\\RabbitFX\\GlowMap = ref ResourceLights\nrun = CommandList\\RabbitFX\\Run\n")
    cleanup.write_bytes(b"namespace = Coat\n[CommandListEnd]\nrun = CommandList\\RabbitFX\\Clear\n")
    cleanup.with_suffix(".ini.bak").write_bytes(b"earlier backup")
    before = selection.read_bytes()
    result = subprocess.run([*converter, "--apply", split], capture_output=True)
    if result.returncode != 1 or selection.read_bytes() != before or selection.with_suffix(".ini.bak").exists():
        raise AssertionError("a backup conflict left a split material partially converted")
    cleanup.with_suffix(".ini.bak").unlink()
    subprocess.run([*converter, "--apply", split], check=True, capture_output=True)
    if selection.with_suffix(".ini.bak").read_bytes() != before or not cleanup.with_suffix(".ini.bak").exists():
        raise AssertionError("a split material must migrate together with its cleanup")


def benchmark(out, api, reference):
    harness = Path(__file__).resolve().parents[1]
    fixture = out / f"{api}-original"
    if api == "vk":
        arguments = ["--pool", "--frames", "150", "--warmup", "30", "--min-seconds", "0", "--draws", "200"]
        trigger = VK_TRIGGER
        legacy = r"""Resource\RabbitFX\Diffuse = ref ResourceAlbedo
run = CommandList\RabbitFX\SetTextures"""
        assets = ["tex_rgba.dds", "tri_vb.buf", "tri_ib.buf"]
        draw = "drawindexedinstanced = 3, INSTANCE_COUNT, 0, 0, FIRST_INSTANCE"
        prefix = b"recording and submitting: "
    else:
        arguments = ["frames=150", "warmup=30", "passes=1", "meshes=200", "dump=picture.bmp", "dxil", "late-pipelines"]
        trigger = "[ShaderRegexDraw]\nshader_model = ps_5_0"
        legacy = r"""Resource\RabbitFX\Lightmap = ref ResourceAlbedo
run = CommandList\RabbitFX\SetTexturesDX12"""
        profile = """namespace = Surface
[TextureLayoutPair]
match = ps->target_count == 1 && ps->srv_dimension(0) == 4 && ps->srv_dimension(1) == 4
ps-t0 = lightmap
ps-t1 = lightmap"""
        assets = ["tex_rgba.dds"]
        draw = ""
        prefix = b"of that recording and executing "
    times = {"legacy": [], "native": []}
    for case, commands in (("control", ""), ("legacy", legacy), ("native", legacy)):
        directory = out / f"benchmark-{api}-{case}"
        mods = directory / "Mods"
        mods.mkdir(parents=True)
        for asset in fixture.iterdir():
            if asset.suffix in (".exe", ".dll", ".spv"):
                shutil.copy2(asset, directory)
        for name in assets:
            shutil.copy2(fixture / "Mods" / name, mods)
        subprocess.run([sys.executable, harness / "common/make_ini.py", directory / "d3dx.ini",
                        "Loader.target=harness.exe", "Loader.require_admin=false", "System.check_foreground_window=0",
                        "Rendering.track_region_hashes=1", "Rendering.rabbitfx_compatibility=off",
                        "Hunting.vk_dump_hashes=0", "Logging.log_level=off",
                        "System.config_initialization_delay=0"], check=True)
        text(mods / "case.ini", f"""namespace = Sample
[ResourceAlbedo]
filename = tex_rgba.dds

{trigger}
{commands}
{draw}
""")
        if case == "control":
            result = execute(directory / "harness.exe", arguments, directory)
            baseline = next(line for line in result.splitlines() if line.startswith(b"picture checksum"))
        elif case == "legacy":
            shutil.copy2(reference, mods / "RabbitFX.ini")
        else:
            layout = []
            if api == "dxil":
                text(mods / "layout.ini", profile)
                layout = ["--layout", mods / "layout.ini"]
            subprocess.run([sys.executable, "-B", harness.parent / "migrate_rabbitfx.py",
                            "--apply", "--summary", *layout, mods], check=True)

    checksum = None
    for pair in range(5):
        for case in (reversed(times) if pair % 2 else times):
            directory = out / f"benchmark-{api}-{case}"
            result = execute(directory / "harness.exe", arguments, directory)
            (directory / f"pair-{pair}.log").write_bytes(result)
            picture = next(line for line in result.splitlines() if line.startswith(b"picture checksum"))
            if picture == baseline or (checksum and picture != checksum):
                raise AssertionError(f"{case}: incompatible reference or unequal rendered images")
            checksum = picture
            timing = next(line.strip() for line in result.splitlines()
                          if line.strip().startswith(prefix) and b" ms" in line)
            times[case].append(float(timing.removeprefix(prefix).split()[0]))
    for case, samples in times.items():
        print(f"{api} {case}: {median(samples):.3f} ms recording and submitting, samples {samples}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True, help="shader-scope harness")
    parser.add_argument("--dll", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--benchmark-vulkan", type=Path, metavar="RabbitFX.ini",
                        help="compare the EFMI Vulkan SetTextures helper with its migrated equivalent")
    parser.add_argument("--benchmark-dxil", type=Path, metavar="RabbitFX.ini",
                        help="compare WWMI SetTexturesDX12 with a shared layout on a two-texture shader")
    parser.add_argument("--api", choices=["dx11", "dxbc", "dxil", "vk"], nargs="+",
                        default=["dx11", "dxbc", "dxil", "vk"])
    args = parser.parse_args()
    references = {"vk": args.benchmark_vulkan, "dxil": args.benchmark_dxil}
    for api, reference in references.items():
        if reference and (api not in args.api or not reference.is_file()):
            parser.error(f"benchmark requires {api} and a RabbitFX.ini file")
    harness = Path(__file__).resolve().parents[1]
    dependencies = harness.parents[1] / "Dependencies"
    out = args.output.resolve()
    out.mkdir(parents=True)
    converter = [sys.executable, "-B", harness.parent / "migrate_rabbitfx.py", "--summary"]
    check_migration_files(converter, out / "migration")
    scope = args.exe.resolve()
    if "dx11" in args.api:
        execute(scope, ["compile", out], out)
        (out / "material-vs.bin").replace(out / "vs.bin")
        (out / "material.bin").replace(out / "ps.bin")

    for api in args.api:
        images = {}
        comparisons = REFERENCES.copy()
        if api != "dx11":
            comparisons["emission"] += ("switch_effect",)
        if api == "vk":
            comparisons["emission"] += ("branch_emission",)
        if api != "vk":
            comparisons["original"] += ("migrated_other_set",)
        if api in ("dxil", "dxbc"):
            comparisons["color_second_green"] = ("color_second_shift",)
        if api != "dxbc":
            comparisons["color_green"] += ("color_preceding",)
        if api == "dx11":
            comparisons["skip"] += ("migrated_efmi_pending",)
            comparisons["physical"] += ("migrated_efmi", "migrated_efmi_clipped", "migrated_wwmi_eye", "branch_pair", "branch_direct",
                                        "compat_efmi", "compat_efmi_compound", "compat_wwmi_eye")
            comparisons["emission"] += ("signal_retained",)
        cases = [*comparisons, *(name for group in comparisons.values() for name in group)]
        if api == "dx11":
            cases.extend(("secondary", "secondary_preserved", "migrated_bloom"))
        for case in cases:
            fixture = case.replace("compat_", "migrated_", 1)
            profile = "auto"
            if case.startswith("compat_"):
                profile = {"compat_efmi": "EFMI", "compat_efmi_compound": "EFMI", "compat_wwmi_eye": "auto", "compat_wwmi_reset": "WWMI",
                           "compat_wwmi_pass": "WWMI", "compat_helper": "EFMI" if api == "vk" else "WWMI"}.get(case, "generic")
            bias = "bias" in case
            color = "color" in case
            sample = 31 if case == "color_missing" else int(case.startswith("color_second"))
            bloom = case.startswith("bloom_") or case == "migrated_bloom"
            target = {"unavailable_target": 7, "secondary": 1, "bloom_secondary": 1}.get(case, 0)
            auxiliary = 7 if case.startswith("bloom_missing") else 1 - target if bloom else -1
            directory = out / f"{api}-{case}"
            mods = directory / "Mods"
            mods.mkdir(parents=True)
            for name in ("d3dcompiler_47.dll", "dxcompiler.dll", "dxil.dll", "SPIRV-Tools-shared.dll"):
                shutil.copy2(dependencies / name, directory)
            shutil.copy2(args.dll, directory / "d3d11.dll")
            subprocess.run([sys.executable, harness / "common/make_ini.py", directory / "d3dx.ini",
                            "Loader.target=harness.exe", "Loader.require_admin=false",
                            "System.check_foreground_window=0", "System.skip_early_includes_load=0",
                            "Rendering.track_region_hashes=1", "Hunting.vk_dump_hashes=1", "Hunting.dx12_dump_hashes=1",
                            "Rendering.material_uv=30" if case == "unavailable_uv" else "Rendering.material_uv=-1",
                            f"Rendering.material_color_sample={sample}", f"Rendering.material_profile={profile}",
                            f"Rendering.material_target={target}", f"Rendering.material_bloom_target={auxiliary}",
                            "Logging.unbuffered=1", "Logging.log_level=info",
                            "System.config_initialization_delay=0"], check=True)
            if api == "dx11":
                exe = scope
                shader = None
                if fixture.startswith("migrated_efmi"):
                    shader = "clipped" if case.endswith("_clipped") else "shadow"
                elif fixture == "migrated_wwmi_eye":
                    shader = "eye"
                elif case in ("branch_pair", "branch_direct"):
                    shader = "branch" if case == "branch_pair" else "branch-direct"
                    text(mods / "branch.ini", """namespace = Sample
[TextureLayoutMask]
match = 1
ps-t3 = diffuse
supplement = ps->branch_pair(0, 3) < 0
match = ps->branch_pair(3, 0) == 1
ps-sample1 = cutout_map
ps-sample2 = cutout_map

[MaterialBranch]
layout = TextureLayoutMask
diffuse = ResourceGreen
cutout_map = ResourceRed
""")
                elif bias or color:
                    shader = "bias" if bias else "color"
                if shader:
                    shutil.copy2(out / "vs.bin", directory)
                    shutil.copy2(out / f"material-{shader}.bin", directory / "ps.bin")
                options = ["dx11-signal" if case in ("signal_buffer", "migrated_signal", "signal_retained") else "dx11-mrt", directory / "d3d11.dll", directory if shader else out]
                vs = fnv64((out / "vs.bin").read_bytes())
                trigger = f"[ShaderOverrideMaterial]\nhash = {vs}"
                if case == "bloom_primary":
                    text(mods / "legacy.ini", """[ShaderRegexLegacyResources]
shader_model = ps_5_0

[ShaderRegexLegacyResources.Pattern]
dcl_output

[ShaderRegexLegacyResources.InsertDeclarations]
dcl_resource_texture2d (float,float,float,float) t89
dcl_resource_texture2darray (float,float,float,float) t88
dcl_resource_buffer (float,float,float,float) t87
dcl_resource_texture2d (float,float,float,float) t126
dcl_resource_texture2d (float,float,float,float) t127
""")
                slot = 3
            elif api == "vk":
                exe = shutil.copy2(harness / "vk/bin/harness.exe", directory)
                for spv in (harness / "vk/bin").glob("*.spv"):
                    shutil.copy2(spv, directory)
                if bloom:
                    shutil.copy2(harness / "vk/bin/ps_mrt.spv", directory / "ps.spv")
                if case in ("signal_buffer", "migrated_signal"):
                    shutil.copy2(harness / "vk/bin/ps_signal.spv", directory / "ps.spv")
                if bias:
                    shutil.copy2(harness / "vk/bin/ps_bias.spv", directory / "ps.spv")
                if case == "branch_emission":
                    shutil.copy2(harness / "vk/bin/ps_branch.spv", directory / "ps.spv")
                # Vulkan compiles patched pipelines asynchronously after the first draw.
                options = ["--pool", "--frames", "60", "--min-seconds", "0.5"]
                if bias:
                    options.append("--material-array")
                for name in ("tri_vb.buf", "tri_ib.buf"):
                    shutil.copy2(harness / "vk/case/Mods" / name, mods)
                trigger = VK_TRIGGER
                slot = 0
            else:
                exe = shutil.copy2(harness / "dx12/bin/harness.exe", directory)
                options = ["frames=8", "passes=1", "meshes=70", "dump=picture.bmp"]
                if api == "dxil":
                    options += ["dxil", "late-pipelines"]
                if bloom:
                    options.append("material-mrt")
                if bias:
                    options.append("material-bias")
                trigger = "[ShaderRegexMaterial]\nshader_model = ps_5_0"
                # FXC samples t1 first in the harness blend, DXC samples t0 first.
                slot = 1 if api == "dxbc" and not bias else 0
            shutil.copy2(harness / "vk/case/Mods/tex_rgba.dds", mods)
            mask = bytearray((mods / "tex_rgba.dds").read_bytes())
            mask[131::4] = bytes(len(mask[131::4]))
            (mods / "mask.dds").write_bytes(mask)
            if bias:
                text(mods / "layout.ini", f"""namespace = Surface
[TextureLayoutRain]
match = ps->sample_bias(2) >= 0 || ps->sample_bias_run(3) >= 0 || ps->sample_after_discard(1, 1) >= 0
filter_index = 11.2
ps-t{slot} = diffuse
match = ps->discard_count == 1 && ps->sample_bias(0) == {slot} && ps->sample_bias(1) == {slot} && ps->sample_after_discard(ps->discard_count, 0) == {slot}
filter_index = 11.1
ps-t[ps->sample_bias_run(2)] = rain
""")
                if case in ("migrated_bias_special", "bias_inactive", "bias_mixed"):
                    text(mods / "samples.ini", f"""namespace = Sample
[TextureLayoutParts]
match = ps->sample_bias(0) == {slot}
ps-t{slot} = diffuse

supplement = ps->discard_count == 1
match = ps->sample_after_discard(1, 0) == {slot} && ps->sample_after_discard(1, 1) < 0
ps-sample2 = special
ps-sample0 = cutout_map
ps-bias1 = lightmap

supplement = ps->discard_count == 0
match = 1
ps-sample1 = rain

[MaterialMixed]
layout = TextureLayoutParts
diffuse = ResourceGreen
cutout_map = ResourceRed
lightmap = ResourceBlue

[MaterialWeather]
layout = TextureLayoutParts
diffuse = ResourceGreen
rain = ResourceRed
""")
                if case in ("bias_first", "bias_pair", "bias_reset"):
                    if case == "bias_pair" and api == "dx11":
                        text(mods / "legacy.ini", r"""[ShaderRegexPreceding]
shader_model = ps_5_0
temps = other

[ShaderRegexPreceding.Pattern]
(?<base>^sample_b_indexable\(texture2d\)[^\n]*\n)

[ShaderRegexPreceding.Pattern.Replace]
sample_b_indexable(texture2d)(float,float,float,float) ${other}.xyzw, v0.xyxx, t125.xyzw, s0, l(0.0)\n
${base}

[ShaderRegexPreceding.InsertDeclarations]
dcl_resource_texture2d (float,float,float,float) t125
""")
                    text(mods / "samples.ini", r"""namespace = Sample
[TextureLayoutSamples]
match = ps->sample_bias(0) >= 0 && ps->sample_bias(0) == ps->sample_bias(1)
ps-bias0 = lightmap
ps-bias1 = diffuse

[MaterialFirst]
layout = TextureLayoutSamples
lightmap = ResourceRed

[MaterialPair]
layout = TextureLayoutSamples
lightmap = ResourceRed
diffuse = ResourceBlue
""")
                text(mods / "bias.ini", r"""namespace = Sample
[MaterialRain]
layout = TextureLayout\Surface\Rain
rain = ResourceGreen
""")
            if "profile" in case:
                targets = 2 if api == "dx11" else 1
                text(mods / "layout.ini", f"""namespace = Surface
[TextureLayoutBody]
condition = ps->target_count == {targets}
match = ps->srv_dimension({slot}) != 4
ps-t{slot} = lightmap
match = ps->srv_dimension(ps->srv_sampled(0)) == 4
ps-t[ps->srv_sampled(0)] = material_map
match = 1
ps-t{slot} = lightmap
""")
                text(mods / "other.ini", f"""namespace = Surface
[TextureLayoutRefresh]
match = ps-t{slot}->width <= 0
ps-t{slot} = lightmap
match = 1
ps-t{slot} = diffuse

[TextureLayoutSplit]
match = ps-t{slot}->width <= 0
ps-t{slot} = diffuse

[TextureLayoutOther]
match = ps->target_count == {targets + 1}
ps-t{slot} = diffuse

[TextureLayoutCollision]
match = 1
ps-t{slot} = diffuse
ps-t[ps->srv_sampled(0)] = normal

[TextureLayoutAbsent]
match = 1
ps-t{slot} = diffuse
ps-t[ps->srv_sampled(8)] = normal

[TextureLayoutInvalid]
match = 1
ps-t{slot} = diffuse
ps-t78 = diffuse
""")
            for name, pixel in (("green", [0, 255, 0, 255]), ("faint", [0, 255, 0, 85]), ("red", [255, 0, 0, 255]),
                                ("yellow", [255, 255, 0, 255]), ("blue", [0, 0, 255, 255]),
                                ("partial", [85, 170, 0, 255]), ("magenta", [255, 0, 255, 255])):
                mask[128:] = bytes(pixel) * ((len(mask) - 128) // 4)
                (mods / f"{name}.dds").write_bytes(mask)
            if case.startswith("color_second"):
                slot = 1 - slot
            red = f"ps-t{slot} = ref ResourceRed\n"
            shift = red + "material_color = MaterialColor"
            legacy = red + r"""$\RabbitFX\h = $gain * 40
Resource\RabbitFX\FXMap = ref ResourceRed
run = CommandList\RabbitFX\ColorShift"""
            if color:
                text(mods / "color.ini", """namespace = Sample
[MaterialColor]
color_mask = ResourceRed
hue = 120

[MaterialMasked]
color_mask = ResourceGreen
hue = 120

[MaterialOff]
color_mask = ResourceRed
hue = 120
interpolate = 0
""")
            if case == "color_preceding" or (api == "dxil" and case == "color_replacement"):
                if api == "dx11":
                    text(mods / "legacy.ini", r"""[ShaderRegexPreceding]
shader_model = ps_5_0
temps = other

[ShaderRegexPreceding.Pattern]
(?<base>^sample_l_indexable\(texture2d\)[^\n]*\n)

[ShaderRegexPreceding.Pattern.Replace]
sample_l_indexable(texture2d)(float,float,float,float) ${other}.xyzw, v0.xyxx, t125.xyzw, s0, l(0.0)\n
${base}

[ShaderRegexPreceding.InsertDeclarations]
dcl_resource_texture2d (float,float,float,float) t125
""")
                elif api == "dxil":
                    text(mods / "legacy.ini", r"""[ShaderRegexPreceding]
shader_model = ps_6_0
dx12_match_registers = t0 t1

[ShaderRegexPreceding.DxilPattern]
(?<base>^  %\d+(?<sample> = call %dx\.types\.ResRet\.f32 @dx\.op\.sample[^\n]*\n))

[ShaderRegexPreceding.DxilPattern.Replace]
%zz_unused${sample}${base}
""")
                else:
                    with (directory / "d3dx.ini").open("a", encoding="utf-8") as config:
                        config.write(r"""
[ShaderRegexAhead]
shader_model = ps_5_0

[ShaderRegexAhead.SpirvPattern]
(?<base>^%\d+(?<sample> = OpImageSampleImplicitLod [^\n]*\n))

[ShaderRegexAhead.SpirvPattern.Replace]
%zz_unused${sample}${base}
""")
            if case == "color_replacement":
                text(mods / "replacement.ini", """namespace = Sample
[TextureLayoutReplacement]
match = 1
ps-sample0 = diffuse

[MaterialReplacement]
layout = TextureLayoutReplacement
diffuse = ResourceRed
""")
            if case == "migrated_nested_clear":
                text(mods / "child.ini", r"""namespace = Sample
[CommandListChild]
run = CommandList\RabbitFX\SetTextures
""")
            forward = "run = CommandListChoose\n" + r"run = CommandList\RabbitFX\SetTextures"
            if case == "migrated_forward":
                text(mods / "a.ini", "namespace = Sample\n; run = CommandList\\RabbitFX\\SetTextures\n")
            if case == "migrated_effect_nested":
                text(mods / "child.ini", r"""namespace = Sample
[CommandListChild]
run = CommandList\RabbitFX\Run
""")
            if case == "migrated_split_pass":
                text(mods / "child.ini", r"""namespace = Sample
[CommandListChild]
Resource\RabbitFX\Diffuse = ref ResourceAlbedo
run = CommandList\RabbitFX\SetTextures
""")
            if fixture.startswith("migrated_forward"):
                text(mods / "select.ini", r"""namespace = Sample
[CommandListChoose]
Resource\RabbitFX\Diffuse = ref ResourceAlbedo
if $gain < 0
    Resource\RabbitFX\NormalMap = ref ResourceRed
endif
""")
            helper = "SetTexturesVulkan" if api == "vk" else "SetTexturesDX12"
            if fixture in ("migrated_wwmi_pass", "migrated_split_pass"):
                text(mods / "profile.ini", f"""namespace = WWMI_Materials
[TextureLayoutCharacter]
match = ps-t{slot}->width <= 0
filter_index = 1718.1
ps-t{slot} = diffuse
""")
            if case == "compat_wwmi_reset":
                text(mods / "profile.ini", f"""namespace = WWMI_Materials
[TextureLayoutCharacter]
match = 1
ps-t{slot} = diffuse
""")
            if case == "compat_helper" and api != "vk":
                text(mods / "profile.ini", f"""namespace = WWMI_Materials
[TextureLayoutCharacter]
match = ps->srv_sampled(0) == {slot}
ps-t{slot} = diffuse
""")
            if case == "compat_wwmi_eye":
                text(directory / "d3dx_user.ini", "[Constants]\n$\\rabbitfx\\censor = 0\n")
                text(mods / "core.ini", "namespace = WWMIv1\n[CommandListCore]\n")
            if case == "compat_fork":
                fixture = "migrated_direct"
                text(mods / "provider.ini", "namespace = RabbitFX\n[ResourceDiffuse]\n[CommandListSetTextures]\nResourceDiffuse = null\n")
            draw = "drawindexedinstanced = 3, INSTANCE_COUNT, 0, 0, FIRST_INSTANCE" if api == "vk" else "draw = from_caller"
            commands = {
                "migrated_wwmi_pass": fr"""ps-t{slot} = null
Resource\RabbitFX\Diffuse = ref ResourceAlbedo
run = CommandList\RabbitFX\SetTextures
if ps != $\RabbitFX\RabbitFXID
    material_textures = null
endif""",
                "migrated_split_pass": f"""ps-t{slot} = null
if ps == 1718.1
    run = CommandListChild
endif""",
                "migrated_effect_nested": r"""run = CommandList\RabbitFX\SetTextures
$\RabbitFX\brightness = 3
Resource\RabbitFX\GlowMap = ref ResourceFaint
if $gain < 0
    run = CommandList\RabbitFX\Run
endif
run = CommandListChild""",
                "migrated_wwmi_reset": r"""$\RabbitFX\brightness = 0
Resource\RabbitFX\GlowMap = ref ResourceRed
run = CommandList\RabbitFX\Run
run = CommandList\RabbitFX\Clear
Resource\RabbitFX\GlowMap = ref ResourceGreen
run = CommandList\RabbitFX\Run""",
                "migrated_slot_clear": r"""Resource\RabbitFX\Diffuse = ref ResourceAlbedo
run = CommandList\RabbitFX\SetTextures
material_textures = null
if $\RabbitFX\vk_diffuse >= 0
    handling = skip
endif""",
                "migrated_direct": r"""Resource\RabbitFX\Diffuse = ref ResourceAlbedo
run = CommandList\RabbitFX\SetTextures""",
                "migrated_combined": r"""Resource\RabbitFX\GlowMap = ref ResourceGreen
Resource\RabbitFX\FXMap = ref ResourceMask
run = CommandList\RabbitFX\Run""",
                "migrated_conditional_mask": r"""Resource\RabbitFX\GlowMap = ref ResourceGreen
if $gain < 0
    Resource\RabbitFX\FXMap = ref ResourceMask
endif
run = CommandList\RabbitFX\Run""",
                "migrated_mask_empty": r"""Resource\RabbitFX\GlowMap = ref ResourceGreen
Resource\RabbitFX\FXMap = null
run = CommandList\RabbitFX\Run""",
                "migrated_other_set": r"""Resource\RabbitFX\Diffuse = ref ResourceAlbedo
run = CommandList\RabbitFX\SetTexturesVulkan""",
                "migrated_helper": "Resource\\RabbitFX\\Diffuse = ref ResourceAlbedo\n" + f"run = CommandList\\RabbitFX\\{helper}\n" * 2,
                "migrated_role": r"""Resource\RabbitFX\Diffuse = ref ResourceMask
run = CommandList\RabbitFX\SetTextures
if $\RabbitFX\vk_diffuse >= 0
    ps-t[$\RabbitFX\vk_diffuse] = ref ResourceAlbedo
endif""",
                "migrated_forward": forward,
                "migrated_nested_clear": r"""Resource\RabbitFX\Diffuse = ref ResourceAlbedo
run = CommandListChild
run = CommandList\RabbitFX\SetTextures""",
                "migrated_branch": r"""Resource\RabbitFX\Diffuse = ref ResourceAlbedo
if $gain < 0
    run = CommandList\RabbitFX\SetTextures
else
    run = CommandList\RabbitFX\SetTextures
endif""",
                "migrated_effect_branch": r"""run = CommandList\RabbitFX\SetTextures
$\RabbitFX\brightness = 3
Resource\RabbitFX\GlowMap = ref ResourceFaint
if $gain < 0
    run = CommandList\RabbitFX\Run
else
    run = CommandList\RabbitFX\Run
endif""",
                "migrated_forward_clear": forward + "\n" + r"run = CommandList\RabbitFX\SetTextures",
                "migrated_optional": r"""Resource\RabbitFX\Diffuse = ref ResourceAlbedo
if $gain < 0
    Resource\RabbitFX\LightMap = ref ResourceGreen
endif
run = CommandList\RabbitFX\SetTextures""",
                "profile_role": f"""material_textures = MaterialProfile
if ps->material_slot(material_map) != {slot}
    material_effects = MaterialMask
endif""",
                "profile_role_clear": """material_textures = MaterialProfile
material_textures = null
if ps->material_slot(material_map) >= 0
    material_effects = MaterialMask
endif""",
                "color_green": f"ps-t{slot} = ref ResourceGreen",
                "color_red": red,
                "color_shift": shift,
                "color_preceding": shift,
                "color_replacement": f"""ps-t{slot} = ref ResourceBlue
material_textures = MaterialReplacement
material_color = MaterialColor""",
                "color_missing": shift,
                "color_second_green": f"ps-t{slot} = ref ResourceGreen",
                "color_second_shift": shift,
                "color_masked": red + "material_color = MaterialMasked",
                "color_zero": red + "material_color = MaterialOff",
                "color_reset": shift + "\nmaterial_color = null",
                "color_keep": shift + "\nmaterial_effects = MaterialGreen\nmaterial_effects = null",
                "migrated_color": legacy,
                "migrated_color_reset": legacy + "\n" + r"run = CommandList\RabbitFX\Clear",
                "original": "",
                "physical": f"ps-t{slot} = ref ResourceAlbedo",
                "migrated_profile": r"""Resource\RabbitFX\MaterialMap = ref ResourceAlbedo
Resource\RabbitFX\Lightmap = ref ResourceEmpty
run = CommandList\RabbitFX\SetTextures""",
                "profile_effect": f"ps-t{slot} = null\nmaterial_textures = MaterialMapped\nmaterial_effects = MaterialMappedMask",
                "profile_refresh": f"""ps-t{slot} = null
material_textures = MaterialRefresh
material_textures = null
ps-t{slot} = ref ResourceMask
material_textures = MaterialRefresh""",
                "profile_inactive": "material = MaterialOther",
                "profile_restore": "material = MaterialProfile\nmaterial = null",
                "profile_invalid": "material = MaterialBadLayout",
                "profile_collision": "material = MaterialCollision",
                "profile_absent": "material = MaterialAbsent",
                "automatic": "material = MaterialBody",
                "expression": "material = MaterialSelected",
                "restore": "material = MaterialBody\nmaterial = null",
                "invalid": "material = MaterialBody\nmaterial = MaterialInvalid",
                "inactive": "material = MaterialInactive",
                "skip": "handling = skip" if api != "vk" else "",
                "cutout": "material = MaterialMask",
                "opaque": "material = MaterialOpaque",
                "reset": "material = MaterialMask\nmaterial = null",
                "emission": "material = MaterialGreen",
                "overwritten": "material = MaterialGreen\nps-t89 = ref ResourceBlue",
                "branch_emission": "material = MaterialGreen",
                "switch_effect": f"material = MaterialMask\n{draw}\nmaterial = MaterialGreen",
                "signal_rgb": "capture_emission = EmissionSourceColor\nmaterial = MaterialSignal",
                "signal_buffer": "capture_emission = EmissionSourceGame\nmaterial = MaterialGame",
                "migrated_bias_special": r"""Resource\RabbitFX\Diffuse = ref ResourceGreen
Resource\RabbitFX\SpecialMap = ref ResourceRed
run = CommandList\RabbitFX\SetTextures""",
                "bias_inactive": "material_textures = MaterialWeather",
                "bias_mixed": "material_textures = MaterialMixed",
                "branch_pair": "material_textures = MaterialBranch",
                "branch_direct": "material_textures = MaterialBranch",
                "bias_reference": f"ps-t{slot} = ref ResourceGreen",
                "bias_partial": f"ps-t{slot} = ref ResourcePartial",
                "bias_discard": f"ps-t{slot} = ref ResourceMagenta",
                "bias_first": f"ps-t{slot} = ref ResourceGreen\nmaterial_textures = MaterialFirst",
                "bias_pair": f"ps-t{slot} = ref ResourceGreen\nmaterial_textures = MaterialPair",
                "bias_reset": f"ps-t{slot} = ref ResourceGreen\nmaterial_textures = MaterialPair\nmaterial_textures = null",
                "bias_layout": r"""if ps->material_pass(TextureLayout\Surface\Rain) == 11.1
    material_textures = MaterialRain
endif""",
                "migrated_wwmi_eye": r"""if ps == $\RabbitFX\RabbitFXID
    Resource\RabbitFX\Diffuse = ref ResourceGreen
    run = CommandList\RabbitFX\SetTextures
endif""",
                "migrated_efmi_clipped": r"""if ps == $\RabbitFX\RabbitFXMain
    Resource\RabbitFX\Diffuse = ref ResourceGreen
    run = CommandList\RabbitFX\SetTextures
endif""",
                "migrated_efmi_compound": r"""if (ps==$\RabbitFX\RabbitFXMain) || (ps==1718.2 && $gain > 0)
    Resource\RabbitFX\DiscardMap = ref ResourceGreen
    run = CommandList\RabbitFX\SetTextures
endif""",
                "migrated_efmi_pending": r"""ps-t0 = ref ResourceGreen
Resource\RabbitFX\GlowMap = ref ResourceGreen
if ps == 1718.2
    run = CommandList\RabbitFX\Run
    handling = skip
endif""",
                "migrated_efmi": r"""if ps == 1718.2
    Resource\RabbitFX\DiscardMap = ref ResourceGreen
    run = CommandList\RabbitFX\SetTextures
endif""",
                "migrated_bias": r"""if ps == $\RabbitFX\RabbitFXMain && DRAW_TYPE > 0
    Resource\RabbitFX\Rainmap = ref ResourceGreen
    run = CommandList\RabbitFX\SetTextures
elif ps == 11.2
    handling = skip
endif""",
                "signal_max": "capture_emission = EmissionSourceRed\nmaterial = MaterialPeak",
                "yellow": "material = MaterialYellow",
                "signal_retained": """if $selected < 0
    capture_emission = EmissionSourceColor
    $selected = 1
else
    expire_emission = EmissionSourceColor
    material = MaterialSignal
endif""",
                "migrated_signal": r"""ps-u4 = ResourceFXBuffer
$\RabbitFX\brightness = 0.577350269
run = CommandList\RabbitFX\ERun
ps-u4 = ResourceFXBuffer
run = CommandList\RabbitFX\UpdateFXBuffer
Resource\RabbitFX\SetFXBuffer = ref ResourceFXBuffer
$\RabbitFX\syncBrightnessOnly = 1
ps-t17 = ResourceGreen
run = CommandList\RabbitFX\Run""",
                "signal_empty": "material = MaterialSignal",
                "signal_clear": "capture_emission = EmissionSourceColor\nclear_emission = EmissionSourceColor\nmaterial = MaterialSignal",
                "signal_missing": "capture_emission = EmissionSourceBuffer\nmaterial = MaterialBuffer",
                "signal_cutout": "material = MaterialMaskedSignal",
                "signal_strength": "capture_emission = EmissionSourceHalfRed\nmaterial = MaterialStrength",
                "signal_response": "clear_emission = EmissionSourceFade\ncapture_emission = EmissionSourceFade\nmaterial = MaterialFade",
                "signal_shift": "capture_emission = EmissionSourceRed\nmaterial = MaterialShifted",
                "signal_restore": "capture_emission = EmissionSourceRed\nmaterial = MaterialShifted\nmaterial = MaterialGreen",
                "scaled": "material = MaterialScaled",
                "zero": "material = MaterialZero",
                "clear": "material = MaterialGreen\nmaterial_effects = null",
                "combined": "material = MaterialCombo",
                "retained": "material_textures = MaterialBody\nmaterial_effects = MaterialGreen\nmaterial_effects = null",
                "tint": "material = MaterialTint",
                "threshold": "material = MaterialLow",
                "threshold_high": "material = MaterialHigh",
                "unavailable_uv": "material = MaterialGreen",
                "unavailable_target": "material = MaterialGreen",
                "secondary": "material = MaterialGreen",
                "secondary_preserved": "material = MaterialGreen",
                "half": "material = MaterialHalf",
                "bloom_primary": "material = MaterialBloom",
                "bloom_secondary": "material = MaterialBloom",
                "bloom_missing": "material = MaterialBloom",
                "bloom_missing_cutout": "material = MaterialCombo",
                "bloom_masked": "material = MaterialZero",
                "bloom_reset": "material = MaterialBloom\nmaterial_effects = null",
                "migrated_bloom": r"""$\RabbitFX\brightness = 0.25
Resource\RabbitFX\GlowMap = ref ResourceFaint
run = CommandList\RabbitFX\Run""",
                "occupied": "ps-t90 = ref ResourceAlbedo\nmaterial_effects = MaterialMask",
                "hue": "material = MaterialHue",
                "maximum": "material = MaterialMax",
                "max_zero": "material = MaterialMaxZero",
                "add_zero": "material = MaterialAddZero",
                "migrated_discard": r"""$\RabbitFX\brightness = $gain
Resource\RabbitFX\GlowMap = ref ResourceFaint
run = CommandList\RabbitFX\Run
Resource\RabbitFX\DiscardMap = ref ResourceAlbedo
run = CommandList\RabbitFX\Run
run = CommandList\RabbitFX\SetTextures""",
                "migrated_layout": r"""Resource\RabbitFX\MaterialMap = ref ResourceAlbedo
Resource\RabbitFX\Normalmap = ref ResourceEmpty
run = CommandList\RabbitFX\SetTextures""",
                "migrated_inactive": r"""Resource\RabbitFX\GlowMap = ref ResourceGreen
run = CommandList\RabbitFX\Run""",
                "migrated_alias": r"""$selected = 85
if $\RabbitFX\vk_diffuse >= 0
    ps-t[$\RabbitFX\vk_diffuse] = ref ResourceAlbedo
    Resource\RabbitFX\Diffuse = ref ps-t85
    Resource\RabbitFX\Lightmap = null
    run = CommandList\RabbitFX\SetTextures
endif""",
                "migrated_blend": r"""$\RabbitFX\BLENDMODE = $gain
Resource\RabbitFX\GlowMap = ref ResourceGreen
run = CommandList\RabbitFX\Run""",
                "migrated_hsv": r"""$\RabbitFX\h = 240
$\RabbitFX\s = 0
$\RabbitFX\v = -100
$\RabbitFX\brightness = 2
$\RabbitFX\interpolate = 0.5
Resource\RabbitFX\GlowMap = ref ResourceRed
run = CommandList\RabbitFX\Run""",
                "migrated_slot": r"""$\RabbitFX\brightness = $gain
ps-t17 = ref ResourceFaint
run = CommandList\RabbitFX\Run""",
                "migrated_effect": r"""$\RabbitFX\brightness = 3
Resource\RabbitFX\GlowMap = ref ResourceFaint
run = CommandList\RabbitFX\Run""",
                "migrated": r"""if DRAW_TYPE > 0
    Resource\RabbitFX\Diffuse = ref ResourceAlbedo
else
    Resource\RabbitFX\Diffuse = ref ResourceEmpty
endif
run = CommandList\RabbitFX\SetTextures""",
            }
            if "signal" in case and case != "migrated_signal":
                text(mods / "signals.ini", f"""namespace = Sample
[EmissionSourceColor]
red = 1
green = 0
blue = 0
hue = 120

[EmissionSourceRed]
red = 1
green = 0
blue = 0

[EmissionSourceFade]
red = 0
green = 1
blue = 0
response = 0.5

[EmissionSourceGame]
constant = ps-cb0
vector = {6 if api == "vk" else 1}
brightness = 0.577350269

[MaterialGame]
emission = ResourceGreen
emission_source = EmissionSourceGame
sync_brightness_only = 1

[EmissionSourceBuffer]
constant = ps-cb12
vector = 1

[MaterialPeak]
emission = ResourceGreen
emission_source = EmissionSourceRed
emission_blend = 1

[MaterialSignal]
emission = ResourceRed
emission_source = EmissionSourceColor

[MaterialBuffer]
emission = ResourceRed
emission_source = EmissionSourceBuffer

[MaterialMaskedSignal]
emission = ResourceRed
emission_source = EmissionSourceColor
cutout = ResourceMask

[MaterialStrength]
emission = ResourceGreen
emission_source = EmissionSourceHalfRed
sync_brightness_only = 1

[EmissionSourceHalfRed]
red = 0.5
green = 0
blue = 0

[MaterialFade]
emission = ResourceGreen
emission_source = EmissionSourceFade
sync_brightness_only = 1

[MaterialShifted]
emission = ResourceGreen
emission_source = EmissionSourceRed
hue = 120
""")
            if "profile" in case:
                text(mods / "materials.ini", r"""namespace = Sample
[MaterialProfile]
layout = TextureLayout\Surface\Body
material_map = ResourceAlbedo

[MaterialRefresh]
layout = TextureLayout\Surface\Refresh
diffuse = ResourceAlbedo
lightmap = ResourceMask

[MaterialMapped]
layout = TextureLayout\Surface\Split
diffuse = ResourceAlbedo

[MaterialMappedMask]
layout = TextureLayout\Surface\Split
cutout = ResourceMask

[MaterialOther]
layout = TextureLayout\Surface\Other
diffuse = ResourceAlbedo
emission = ResourceGreen

[MaterialCollision]
layout = TextureLayout\Surface\Collision
diffuse = ResourceAlbedo

[MaterialAbsent]
layout = TextureLayout\Surface\Absent
diffuse = ResourceAlbedo

[MaterialBadLayout]
layout = TextureLayout\Surface\Invalid
diffuse = ResourceAlbedo
""")
            text(mods / "case.ini", f"""namespace = Sample
[Constants]
global $gain = 3
global $selected = -1

[CommandListLayout]
$selected = {slot}

[ResourceEmpty]
[ResourceAlbedo]
filename = tex_rgba.dds
[ResourceMask]
filename = mask.dds
[ResourceGreen]
filename = green.dds
[ResourceFaint]
filename = faint.dds
[ResourceRed]
filename = red.dds

[ResourceBlue]
filename = blue.dds
[ResourcePartial]
filename = partial.dds
[ResourceMagenta]
filename = magenta.dds
[ResourceYellow]
filename = yellow.dds

[MaterialYellow]
emission = ResourceYellow
emission_blend = 1

[MaterialHue]
emission = ResourceRed
hue = 120

[MaterialGreen]
emission = ResourceGreen

[MaterialHalf]
emission = ResourceGreen
brightness = 0.5

[MaterialBloom]
emission = ResourceRed
hue = 120
brightness = 2
bloom_scale = 1 / 2

[MaterialMax]
emission = ResourceGreen
emission_blend = 1

[MaterialMaxZero]
emission = ResourceGreen
brightness = 0
emission_blend = 1

[MaterialAddZero]
emission = ResourceGreen
brightness = 0
emission_blend = 2

[MaterialTint]
emission = ResourceAlbedo
emission_r = 0
emission_g = 1
emission_b = 0

[MaterialLow]
cutout = ResourceFaint
cutout_threshold = 0.25

[MaterialHigh]
cutout = ResourceFaint
cutout_threshold = 0.5

[MaterialZero]
emission = ResourceMask

[MaterialScaled]
emission = ResourceFaint
brightness = 1 + 2

[MaterialCombo]
cutout = ResourceMask
emission = ResourceGreen

[MaterialMask]
cutout = ResourceMask

[MaterialOpaque]
cutout = ResourceAlbedo

[MaterialBody]
diffuse = ResourceAlbedo

[MaterialSelected]
diffuse = ResourceAlbedo
diffuse_slot = ps->srv_sampled(0)

[MaterialInactive]
condition = ps->srv_sampled(0) < 0
diffuse = ResourceAlbedo

[MaterialInvalid]
diffuse = ResourceAlbedo
normal = ResourceAlbedo
normal_slot = 128

{trigger}
{commands[fixture]}
{draw if api == "vk" and case != "skip" else ""}
""")
            if case.startswith("migrated"):
                source = ["--source", "emission=ps-t17"] if case == "migrated_slot" else []
                if case == "migrated_signal":
                    source = ["--source", "emission=ps-t17", "--fx-buffer", f"ResourceFXBuffer=ps-cb0[{6 if api == 'vk' else 1}]"]
                if case == "migrated_helper" and api != "vk":
                    source = ["--slot", "diffuse=ps->srv_sampled(0)"]
                if case == "migrated_discard":
                    source = ["--slot", "discard_map=ps->srv_sampled(0)"]
                if case.startswith("migrated_efmi"):
                    layout = shutil.copy2(harness.parents[1] / "docs/ini-language-extensions/materials/EFMI.ini", mods)
                    source = ["--layout", layout, "--pass", "RabbitFXMain=1718.1", "--pass", "RabbitFXShadow=1718.2"]
                if case == "migrated_wwmi_eye":
                    layout = shutil.copy2(harness.parents[1] / "docs/ini-language-extensions/materials/WWMI.ini", mods)
                    source = ["--layout", layout, "--pass", "RabbitFXID=1718.1"]
                if case in ("migrated_wwmi_pass", "migrated_split_pass"):
                    source = ["--layout", mods / "profile.ini", "--pass", "RabbitFXID=1718.1"]
                if case == "migrated_bias_special":
                    source = ["--layout", mods / "samples.ini"]
                if case == "migrated_bias":
                    source = ["--layout", mods / "layout.ini", "--pass", "RabbitFXMain=11.1", "--pass", "RabbitFXShadow=11.2"]
                if case == "migrated_profile":
                    source = ["--layout", mods / "layout.ini"]
                if case == "migrated_layout":
                    source = ["--prepare", "CommandListLayout", "--slot", "material_map=$selected",
                              "--slot", "normal=-1", "--condition", "$selected >= 0"]
                if case == "migrated_inactive":
                    source = ["--condition", "$gain < 0"]
                if case == "migrated_alias":
                    source = ["--variable", "vk_diffuse=$selected"]
                subprocess.run([*converter, "--apply", *source, mods], check=True)
            if case.startswith("compat_"):
                original = (mods / "case.ini").read_bytes()
            result = execute(exe, options, directory)
            if case.startswith("compat_") and ((mods / "case.ini").read_bytes() != original or list(mods.glob("*.bak"))):
                raise AssertionError(f"{case}: automatic compatibility changed files")
            if api == "vk":
                images[case] = next(line for line in result.splitlines() if line.startswith(b"picture checksum"))
            elif api == "dx11":
                primary = (directory / "primary.rgba").read_bytes()
                secondary = (directory / "secondary.rgba").read_bytes()
                images[case] = secondary if case.startswith("secondary") else primary
                if case == "bloom_primary" and secondary != bytes([0, 128, 0, 255]) * 256:
                    raise AssertionError("DX11: second target did not receive the independently scaled glow")
                if case == "migrated_bloom":
                    scale = 1 + 2 ** (-0.138346 * 0.25)
                    pixel = bytes([0, round(85 * scale), 0, round(255 * scale * 0.25)])
                    if primary != bytes([0, 21, 0, 255]) * 256 or secondary != pixel * 256:
                        raise AssertionError("DX11: incorrect brightness, mask alpha or bloom falloff")
                if case in ("bloom_reset", "bloom_masked") and secondary != bytes([255, 0, 0, 255]) * 256:
                    raise AssertionError("DX11: cleared or masked emission changed the bloom target")
            else:
                images[case] = (directory / "picture.bmp").read_bytes()
        if len({images["bias_reference"], images["bias_partial"], images["bias_discard"]}) != 3:
            raise AssertionError(f"{api}: split sample references must distinguish fallback, replacement and discard")
        if images["color_red"] == images["color_green"]:
            raise AssertionError(f"{api}: physical color references must differ")
        if images["original"] == images["physical"]:
            raise AssertionError(f"{api}: direct texture substitution did not change the image")
        if images["skip"] == images["original"]:
            raise AssertionError(f"{api}: skipping the draw did not change the image")
        if images["emission"] in (images["skip"], images["original"]):
            raise AssertionError(f"{api}: opaque emission must change the output color")
        if images["half"] in (images["emission"], images["original"]):
            raise AssertionError(f"{api}: half-intensity reference must differ from the original and full emission")
        if api == "dx11" and images["emission"] != images["physical"]:
            raise AssertionError("DX11: opaque green emission must cover the triangle")
        if api == "dx11" and images["maximum"] in (images["original"], images["emission"], images["skip"]):
            raise AssertionError("DX11: maximum blend must combine red and green")
        if api == "dx11" and (images["secondary"] != images["emission"] or images["secondary_preserved"] != images["original"]):
            raise AssertionError("DX11: only the selected output should receive emission")
        for expected, cases in comparisons.items():
            for case in cases:
                if images[case] != images[expected]:
                    raise AssertionError(f"{api}: {case} differs from {expected}")
        print(f"{api}: texture selection, restoration, cutout, emission, color and migration passed")
    for api, reference in references.items():
        if reference:
            benchmark(out, api, reference)


if __name__ == "__main__":
    main()
