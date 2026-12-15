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
                 "unavailable_uv", "unavailable_target", "occupied", "max_zero", "add_zero", "inactive_glow",
                 "bloom_missing", "bloom_masked", "bloom_reset", "profile_inactive", "profile_restore", "profile_invalid",
                 "forward_clear", "compat_nested_clear", "profile_role_clear", "profile_collision", "profile_absent",
                 "signal_empty", "signal_clear", "signal_missing", "compat_forward_clear", "compat_fork", "compat_slot_clear",
                 "automatic_disabled", "indirect_output", "compat_local_skip"),
    "physical": ("automatic", "expression", "conditional", "retained", "discard_map", "resolved_slots",
                 "slot_copy", "profile_pair", "profile_refresh", "slot_override", "forward",
                 "compat_optional", "repeated_helper", "profile_role", "compat_direct", "compat_forward", "compat_role",
                 "compat_helper", "compat_custom", "compat_branch", "compat_wwmi_pass", "wwmi_pass", "split_pass",
                 "compat_local_isolation", "compat_local_invalid", "compat_local_layout", "compat_local_slot",
                 "compat_local_split", "compat_local_shared", "compat_local_typo", "compat_local_pass"),
    "skip": ("cutout", "combined", "threshold_high", "bloom_missing_cutout", "profile_effect", "signal_cutout", "compat_combined"),
    "emission": ("scaled", "scaled_effect", "tint", "hue", "interpolated_hsv", "variable_glow", "bloom_primary",
                 "signal_rgb", "signal_restore", "signal_shift", "signal_buffer", "signal_expire", "compat_effect", "compat_hsv", "compat_mask_empty",
                 "compat_wwmi_reset", "compat_conditional_mask", "compat_effect_branch", "compat_effect_nested"),
    "maximum": ("variable_blend", "compat_blend"),
    "yellow": ("signal_max",),
    "bias_reference": ("bias_layout", "bias_guard", "bias_reset", "bias_inactive"),
    "bias_partial": ("bias_first", "bias_special"),
    "bias_discard": ("bias_pair", "bias_mixed"),
    "direct_reference": ("direct_sample",),
    "half": ("bloom_secondary", "signal_strength", "signal_response"),
    "color_green": ("color_shift", "color_replacement", "color_variable", "color_keep", "compat_color"),
    "color_red": ("color_masked", "color_zero", "color_reset", "color_missing", "compat_color_reset"),
}


def benchmark(out, api, reference):
    harness = Path(__file__).resolve().parents[1]
    fixture = out / f"{api}-original"
    if api == "vk":
        arguments = ["--pool", "--frames", "150", "--warmup", "30", "--min-seconds", "0", "--draws", "200"]
        trigger = VK_TRIGGER
        legacy = r"""Resource\RabbitFX\Diffuse = ref ResourceAlbedo
run = CommandList\RabbitFX\SetTextures"""
        native = "material_textures = MaterialBody"
        material = "[MaterialBody]\ndiffuse = ResourceAlbedo"
        assets = ["tex_rgba.dds", "tri_vb.buf", "tri_ib.buf"]
        draw = "drawindexedinstanced = 3, INSTANCE_COUNT, 0, 0, FIRST_INSTANCE"
        prefix = b"recording and submitting: "
    else:
        arguments = ["frames=150", "warmup=30", "passes=1", "meshes=200", "dump=picture.bmp", "dxil", "late-pipelines"]
        trigger = "[ShaderRegexDraw]\nshader_model = ps_5_0"
        legacy = r"""Resource\RabbitFX\Lightmap = ref ResourceAlbedo
run = CommandList\RabbitFX\SetTexturesDX12"""
        native = "material_textures = MaterialPair"
        material = r"""[MaterialPair]
layout = TextureLayout\Surface\Pair
lightmap = ResourceAlbedo"""
        profile = """namespace = Surface
[TextureLayoutPair]
match = ps->target_count == 1 && ps->srv_dimension(0) == 4 && ps->srv_dimension(1) == 4
ps-t0 = lightmap
ps-t1 = lightmap"""
        assets = ["tex_rgba.dds"]
        draw = ""
        prefix = b"of that recording and executing "
    times = {"legacy": [], "native": []}
    for case, commands in (("control", ""), ("legacy", legacy), ("native", native)):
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

{material if case == "native" else ""}

{trigger}
{commands}
{draw}
""")
        if case == "control":
            result = execute(directory / "harness.exe", arguments, directory)
            baseline = next(line for line in result.splitlines() if line.startswith(b"picture checksum"))
        elif case == "legacy":
            shutil.copy2(reference, mods / "RabbitFX.ini")
        elif api == "dxil":
            text(mods / "layout.ini", profile)
        else:
            shutil.copy2(fixture / "Mods" / "TexturePolicy.ini", mods)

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
                        help="compare the EFMI Vulkan SetTextures helper with a native diffuse material")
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
    materials = harness.parents[1] / "docs/ini-language-extensions/materials"
    out = args.output.resolve()
    out.mkdir(parents=True)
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
            comparisons["original"] += ("compat_layout_reject",)
            comparisons["emission"] += ("branch_emission", "compat_zzmi_single", "compat_zzmi_primary")
            comparisons["physical"] += ("compat_local_alternate",)
            comparisons["compat_zzmi_explicit"] = ("compat_zzmi_secondary",)
        if api != "vk":
            comparisons["original"] += ("other_set",)
            comparisons["emission"] += ("compat_zzmi_integer",)
        if api in ("dxil", "dxbc"):
            comparisons["color_second_green"] = ("color_second_shift",)
        if api == "dxil":
            comparisons["direct_reference"] += ("direct_reordered",)
            comparisons["emission"] += ("direct_reordered_glow",)
            comparisons["direct_gradient"] = ("direct_reordered_gradient",)
        if api != "dxbc":
            comparisons["color_green"] += ("color_preceding",)
        if api == "dx11":
            comparisons["original"] += ("compat_bad_material", "compat_effect_consumed", "compat_clear_efmi",
                                        "no_policy", "compat_no_registry", "compat_no_layout", "compat_conflict")
            comparisons["skip"] += ("efmi_pending",)
            comparisons["physical"] += ("efmi_shadow", "efmi_clipped", "wwmi_eye", "branch_pair", "branch_direct",
                                        "compat_efmi", "compat_efmi_compound", "compat_wwmi_eye",
                                        "sample_offset", "sample_output", "compat_clear_wwmi", "automatic_no_params",
                                        "invalid_roles", "compat_numeric", "compat_package", "policy_role",
                                        "compat_provider", "explicit_no_policy")
            comparisons["emission"] += ("signal_retained", "compat_zzmi_toon", "compat_zzmi_invalid", "compat_zzmi_empty",
                                        "direct_glow")
        cases = [*comparisons, *(name for group in comparisons.values() for name in group)]
        if api == "dx11":
            cases.extend(("secondary", "secondary_preserved", "faint_bloom", "sample_cache", "integer_target"))
        if api == "vk":
            cases.append("compat_zzmi_disabled")
        for case in cases:
            direct_output = case.startswith("direct_")
            zzmi = case.startswith("compat_zzmi_")
            read_secondary = case in ("compat_zzmi_secondary", "compat_zzmi_explicit", "compat_zzmi_disabled")
            profile = {
                "compat_efmi": "EFMI", "compat_efmi_compound": "EFMI", "compat_clear_efmi": "EFMI",
                "compat_wwmi_eye": "auto", "compat_wwmi_reset": "WWMI", "compat_clear_wwmi": "WWMI",
                "compat_custom": "auto", "compat_numeric": "auto", "compat_bad_material": "auto", "compat_package": "auto",
                "compat_no_registry": "generic", "compat_no_layout": "WWMI", "compat_conflict": "auto",
                "compat_provider": "auto", "compat_layout_reject": "EFMI", "compat_wwmi_pass": "WWMI",
                "compat_local_slot": "WWMI", "compat_local_split": "WWMI", "compat_local_shared": "WWMI",
                "compat_local_pass": "WWMI", "compat_local_alternate": "EFMI",
                "compat_helper": "EFMI" if api == "vk" else "WWMI",
            }.get(case, "ZZMI" if zzmi else "generic" if case.startswith("compat_") else "auto")
            bias = "bias" in case
            color = "color" in case
            sample = 31 if case == "color_missing" else int(case.startswith("color_second"))
            bloom = case.startswith("bloom_") or case in ("faint_bloom", "compat_zzmi_explicit")
            target = {"unavailable_target": 7, "secondary": 1, "bloom_secondary": 1, "integer_target": 1}.get(case, 0)
            auxiliary = 7 if case.startswith("bloom_missing") else 1 - target if bloom else -1
            if zzmi:
                auxiliary = {"compat_zzmi_explicit": 1, "compat_zzmi_disabled": -1,
                             "compat_zzmi_invalid": "invalid", "compat_zzmi_empty": ""}.get(case)
            directory = out / f"{api}-{case}"
            mods = directory / "Mods"
            mods.mkdir(parents=True)
            if case == "policy_role":
                text(mods / "policy.ini", """namespace = Sample
[TexturePolicy]
slot.fabric = BC5_UNORM 0, R8G8B8A8_UNORM 0

[MaterialFabric]
fabric = ResourceGreen
""")
            elif case not in ("no_policy", "explicit_no_policy", "automatic_disabled"):
                shutil.copy2(materials / "TexturePolicy.ini", mods)
            registry = profile != "auto" or case in ("compat_wwmi_eye", "compat_conflict")
            if registry and case not in ("compat_no_registry", "compat_layout_reject"):
                shutil.copy2(materials / "RabbitFXProfiles.ini", mods)
            if (case in ("compat_efmi", "compat_efmi_compound", "compat_wwmi_eye")
                    or (zzmi and api == "dx11" and case != "compat_zzmi_integer")
                    or (case in ("compat_helper", "compat_local_alternate") and api == "vk")):
                game = "WWMI" if case == "compat_wwmi_eye" else profile
                shutil.copy2(materials / f"{game}.ini", mods)
            for name in ("d3dcompiler_47.dll", "dxcompiler.dll", "dxil.dll", "SPIRV-Tools-shared.dll"):
                shutil.copy2(dependencies / name, directory)
            shutil.copy2(args.dll, directory / "d3d11.dll")
            subprocess.run([sys.executable, harness / "common/make_ini.py", directory / "d3dx.ini",
                            "Loader.target=harness.exe", "Loader.require_admin=false",
                            "System.check_foreground_window=0", "System.skip_early_includes_load=0",
                            "Rendering.track_region_hashes=1", "Hunting.vk_dump_hashes=1", "Hunting.dx12_dump_hashes=1",
                            *(["Rendering.ini_params=-1"] if case == "automatic_no_params" else []),
                            "Rendering.material_uv=30" if case == "unavailable_uv" else "Rendering.material_uv=-1",
                            f"Rendering.material_color_sample={sample}", f"Rendering.material_profile={profile}",
                            f"Rendering.material_target={target}",
                            *([] if auxiliary is None else [f"Rendering.material_bloom_target={auxiliary}"]),
                            "Logging.unbuffered=1", "Logging.log_level=info",
                            "System.config_initialization_delay=0"], check=True)
            if api == "dx11":
                exe = scope
                shader = None
                if direct_output:
                    shader = "output"
                elif case.startswith(("efmi_", "compat_efmi")):
                    shader = "clipped" if case.endswith("_clipped") else "shadow"
                elif case in ("wwmi_eye", "compat_wwmi_eye", "compat_no_layout"):
                    shader = "eye"
                elif case in ("compat_zzmi_toon", "compat_zzmi_invalid", "compat_zzmi_empty"):
                    shader = "toon"
                elif case in ("compat_zzmi_integer", "integer_target"):
                    shader = "integer"
                elif case == "sample_cache":
                    shader = "offset"
                    text(mods / "samples.ini", """namespace = Sample
[TextureLayoutSplit]
match = ps->sample_after_discard(0, 0) == 3
sample_range = 0, 1
ps-sample[ps->discard_count] = first
ps-sample[ps->discard_count + 1] = second
""")
                elif case in ("sample_offset", "sample_output"):
                    shader = case.removeprefix("sample_")
                    text(mods / "samples.ini", """namespace = Sample
[TextureLayoutFirst]
match = ps->sample_after_discard(0, 0) == 3
ps-sample0 = diffuse

[MaterialFirst]
layout = TextureLayoutFirst
diffuse = ResourceGreen
""")
                elif case in ("branch_pair", "branch_direct"):
                    shader = "branch" if case == "branch_pair" else "branch-direct"
                    text(mods / "branch.ini", """namespace = Sample
[TextureLayoutMask]
match = 1
ps-t3 = diffuse
supplement = ps->branch_pair(0, 3) < 0
match = ps->branch_pair(3, 0) == 1
sample_range = 1, 2
ps-sample[ps->branch_pair(3, 0)] = cutout_map
ps-sample[ps->branch_pair(3, 0) + 1] = cutout_map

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
                mode = "dx11-mrt-uint" if shader == "integer" else "dx11-mrt"
                if case in ("signal_buffer", "signal_expire", "signal_retained"):
                    mode = "dx11-signal"
                options = [mode, directory / "d3d11.dll", directory if shader else out]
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
                if bloom or read_secondary or case == "compat_zzmi_primary":
                    shutil.copy2(harness / "vk/bin/ps_mrt.spv", directory / "ps.spv")
                if case in ("signal_buffer", "signal_expire"):
                    shutil.copy2(harness / "vk/bin/ps_signal.spv", directory / "ps.spv")
                if bias:
                    shutil.copy2(harness / "vk/bin/ps_bias.spv", directory / "ps.spv")
                if direct_output:
                    shutil.copy2(harness / "vk/bin/ps_direct.spv", directory / "ps.spv")
                if case == "branch_emission":
                    shutil.copy2(harness / "vk/bin/ps_branch.spv", directory / "ps.spv")
                # Vulkan compiles patched pipelines asynchronously after the first draw.
                options = ["--pool", "--frames", "60", "--min-seconds", "0.5"]
                if read_secondary:
                    options.append("--material-secondary")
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
                if bloom or case.startswith("direct_reordered"):
                    options.append("material-mrt")
                if direct_output:
                    options.append("material-direct")
                if case == "compat_zzmi_integer":
                    options.append("material-mrt-uint")
                if bias:
                    options.append("material-bias")
                trigger = "[ShaderRegexMaterial]\nshader_model = ps_5_0"
                # FXC samples t1 first in the harness blend, DXC samples t0 first.
                slot = 1 if api == "dxbc" and not (bias or direct_output) else 0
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
                if case in ("bias_special", "bias_inactive", "bias_mixed"):
                    text(mods / "samples.ini", f"""namespace = Sample
[TextureLayoutParts]
match = ps->sample_bias(0) == {slot}
ps-t{slot} = diffuse

supplement = ps->discard_count == 1
match = ps->sample_after_discard(1, 0) == {slot} && ps->sample_after_discard(1, 1) < 0
sample_range = 0, 2
ps-sample[ps->sample_count - 1] = special
ps-sample0 = cutout_map
ps-bias1 = lightmap

supplement = ps->discard_count == 0
match = 1
ps-sample1 = rain

[MaterialSpecial]
layout = TextureLayoutParts
diffuse = ResourceGreen
special = ResourceRed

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
            if case.endswith("_gradient"):
                # A uniform texture hides reads from the wrong input signature element.
                mask[128:128 + 64 * 4] = bytes(channel for i in range(64) for channel in (4 * i, 255 - 4 * i, 64, 255))
                (mods / "green.dds").write_bytes(mask)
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

[MaterialVariableColor]
color_mask = ResourceRed
hue = $gain * 40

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
            if case == "compat_nested_clear":
                text(mods / "child.ini", r"""namespace = Sample
[CommandListChild]
run = CommandList\RabbitFX\SetTextures
""")
            forward = "run = CommandListChoose\n" + r"run = CommandList\RabbitFX\SetTextures"
            if case in ("compat_effect_nested", "compat_effect_consumed"):
                text(mods / "child.ini", r"""namespace = Sample
[CommandListChild]
run = CommandList\RabbitFX\Run
""")
            if case == "split_pass":
                text(mods / "child.ini", """namespace = Sample
[CommandListChild]
material_textures = MaterialCharacter
""")
            if case in ("forward", "forward_clear"):
                text(mods / "select.ini", """namespace = Sample
[CommandListChoose]
ResourceSelectedDiffuse = ref ResourceAlbedo
if $gain < 0
    ResourceSelectedNormal = ref ResourceRed
endif
""")
            if case in ("compat_forward", "compat_forward_clear"):
                text(mods / "select.ini", r"""namespace = Sample
[CommandListChoose]
Resource\RabbitFX\Diffuse = ref ResourceAlbedo
if $gain < 0
    Resource\RabbitFX\NormalMap = ref ResourceRed
endif
""")
            helper = "SetTexturesVulkan" if api == "vk" else "SetTexturesDX12"
            if case in ("compat_wwmi_pass", "wwmi_pass", "split_pass"):
                text(mods / "profile.ini", f"""namespace = WWMI_Materials
[TextureLayoutCharacter]
match = ps-t{slot}->width <= 0
filter_index = 1718.1
ps-t{slot} = diffuse
""")
            if case in ("compat_wwmi_reset", "compat_clear_efmi", "compat_clear_wwmi", "compat_zzmi_integer") or (api == "vk" and zzmi):
                text(mods / "profile.ini", f"""namespace = {profile}_Materials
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
            if case == "compat_conflict":
                text(mods / "core1.ini", "namespace = WWMIv1\n[CommandListCore]\n")
                text(mods / "core2.ini", "namespace = EFMIv1\n[CommandListCore]\n")
                for game in ("WWMI", "EFMI"):
                    text(mods / f"{game}.ini", f"namespace = {game}_Materials\n[TextureLayoutCharacter]\nmatch = 1\nps-t3 = diffuse\n")
            if case == "compat_provider":
                provider = b"namespace = RabbitFX\n[ResourceDiffuse]\n[CommandListSetTextures]\nResourceDiffuse = null\n"
                (mods / "provider.ini").write_bytes(provider)
                text(mods / "profile.ini", fr"""namespace = Surface
[RabbitFXProfile]
name = Fabric
layout = TextureLayout\Surface\Fabric
provider.fixture = {fnv64(provider)}
texture.diffuse = albedo

[TextureLayoutFabric]
match = 1
ps-t{slot} = albedo
""")
            if case == "compat_layout_reject":
                text(mods / "profile.ini", r"""namespace = EFMI_Materials
[RabbitFXProfile]
name = EFMI
layout = TextureLayout\EFMI_Materials\Character
texture.diffuse = diffuse
alternate = SetTexturesVulkan
alternate_roles = diffuse
condition = ps->srv_set(ps->srv_sampled(0)) == 1
[TextureLayoutCharacter]
match = 0
ps-t0 = diffuse
""")
            if case == "compat_package":
                text(mods / "core.ini", "namespace = WWMIv1\n[CommandListCore]\n")
            if case in ("compat_custom", "compat_numeric", "compat_bad_material", "compat_package"):
                text(mods / "profile.ini", fr"""namespace = Surface
[RabbitFXProfile]
name = {"WWMI" if case == "compat_package" else "Fabric"}
core = {"WWMIv1" if case == "compat_package" else "Surface"}
layout = TextureLayout\Surface\Fabric
texture.weave = fabric_mask
slot.woven = fabric_mask
texture.trim = trim_mask
slot.trim_slot = trim_mask
pass.surface = 42.0
filter.surface = 7
{"bloom_scale = $undefined" if case == "compat_bad_material" else ""}

[TextureLayoutFabric]
match = ps->srv_sampled(0) == {slot}
filter_index = 7
ps-t{slot} = fabric_mask
""")
            if case == "compat_wwmi_eye":
                text(directory / "d3dx_user.ini", "[Constants]\n$\\rabbitfx\\censor = 0\n")
                text(mods / "core.ini", "namespace = WWMIv1\n[CommandListCore]\n")
            if case == "compat_fork":
                text(mods / "provider.ini", "namespace = RabbitFX\n[ResourceDiffuse]\n[CommandListSetTextures]\nResourceDiffuse = null\n")
            if case.startswith("efmi_") or case == "wwmi_eye":
                game = "WWMI" if case == "wwmi_eye" else "EFMI"
                shutil.copy2(materials / f"{game}.ini", mods)
                text(mods / "character.ini", fr"""namespace = Sample
[MaterialCharacter]
layout = TextureLayout\{game}_Materials\Character
{"discard_map" if case == "efmi_shadow" else "diffuse"} = ResourceGreen

[MaterialCharacterGlow]
layout = TextureLayout\{game}_Materials\Character
emission = ResourcePendingGlow
""")
            if case in ("wwmi_pass", "split_pass"):
                text(mods / "character.ini", r"""namespace = Sample
[MaterialCharacter]
layout = TextureLayout\WWMI_Materials\Character
diffuse = ResourceAlbedo
""")
            direct = r"""Resource\RabbitFX\Diffuse = ref ResourceAlbedo
run = CommandList\RabbitFX\SetTextures"""
            if case in ("compat_local_skip", "compat_local_isolation"):
                text(mods / "local.ini", "namespace = Sample\n[RabbitFXTextures]\ndiffuse_slot = -1\n")
            if case in ("compat_local_slot", "compat_local_split", "compat_local_shared"):
                text(mods / "profile.ini", f"""namespace = WWMI_Materials
[TextureLayoutCharacter]
match = 1
ps-t31 = diffuse
ps-t{slot} = normal
""")
                text(mods / "local.ini", """namespace = Sample
[RabbitFXTextures]
diffuse_slot = ps->srv_sampled(0)
normal_slot = -1
""")
                if case != "compat_local_slot":
                    text(mods / "normal.ini", r"""namespace = Sample
[CommandListNormal]
Resource\RabbitFX\NormalMap = ref ResourceMask
run = CommandList\RabbitFX\SetTextures
""")
                if case == "compat_local_shared":
                    text(mods / "other.ini", r"""namespace = Other
[CommandListApply]
run = CommandList\RabbitFX\SetTextures
""")
            if case in ("compat_local_typo", "compat_local_pass"):
                if case == "compat_local_pass":
                    text(mods / "profile.ini", f"namespace = WWMI_Materials\n[TextureLayoutCharacter]\nmatch = 1\nps-t{slot} = diffuse\n")
                variable = "RabbitFXID" if case == "compat_local_pass" else "vk_difuse"
                text(mods / "other.ini", fr"""namespace = Other
[RabbitFXTextures]
diffuse_slot = $\RabbitFX\{variable}
[CommandListApply]
run = CommandList\RabbitFX\SetTextures
""")
            if case == "compat_local_alternate":
                text(mods / "local.ini", "namespace = Sample\n[RabbitFXTextures]\nlayout = TextureLayoutLocal\n[TextureLayoutLocal]\nmatch = 0\nps-t0 = diffuse\n")
            if case == "compat_local_layout":
                text(mods / "local.ini", f"""namespace = Sample
[RabbitFXTextures]
layout = TextureLayoutLocal
[TextureLayoutLocal]
match = 1
ps-t{slot} = normal
""")
            if case == "compat_local_invalid":
                text(mods / "local.ini", "namespace = Sample\n[RabbitFXTextures]\nlayout = TextureLayoutMissing\n")
            if case == "compat_local_isolation":
                text(mods / "other.ini", r"""namespace = Other
[CommandListApply]
run = CommandList\RabbitFX\SetTextures
""")
            clear = direct + r"""
Resource\RabbitFX\GlowMap = ref ResourceBlue
run = CommandList\RabbitFX\Run
run = CommandList\RabbitFX\Clear"""
            draw = "drawindexedinstanced = 3, INSTANCE_COUNT, 0, 0, FIRST_INSTANCE" if api == "vk" else "draw = from_caller"
            if case == "automatic_disabled":
                text(mods / "policy.ini", "[TexturePolicy]\nautomatic_slots = 0\nslot.diffuse = sampled 0\n")
            if case == "invalid_roles":
                text(mods / "invalid.ini", "namespace = A\n[TextureLayoutBad]\nmatch = 1\n" +
                     "".join(f"ps-t{i} = unused{i}\n" for i in range(26)) + "match = 1\n" +
                     "[MaterialBad]\n" + "".join(f"unused{i} = ResourceEmpty\n" for i in range(26)) +
                     "[ResourceEmpty]\n")
            if direct_output or case == "indirect_output":
                text(mods / "direct.ini", """namespace = Sample
[TextureLayoutDirect]
match = ps->output_sample(0) >= 0
ps-t[ps->sample_after_discard(0, ps->output_sample(0))] = base_color

[MaterialDirect]
layout = TextureLayoutDirect
base_color = ResourceGreen
""")
            commands = {
                "direct_reference": f"ps-t{slot} = ref ResourceGreen",
                "direct_sample": "material_textures = MaterialDirect",
                "direct_reordered": "material_textures = MaterialDirect",
                "direct_glow": red + "material = MaterialGreen",
                "direct_reordered_glow": "material = MaterialGreen",
                "direct_gradient": "material = MaterialGreen",
                "direct_reordered_gradient": "material = MaterialGreen",
                "integer_target": "material = MaterialGreen",
                "indirect_output": "material_textures = MaterialDirect",
                "no_policy": "material = MaterialBody",
                "explicit_no_policy": "material = MaterialSelected",
                "policy_role": "ps-t3 = ref ResourceMask\nmaterial = MaterialFabric",
                "compat_no_registry": direct,
                "compat_local_skip": direct,
                "compat_local_slot": direct,
                "compat_local_split": direct,
                "compat_local_shared": direct,
                "compat_local_typo": direct,
                "compat_local_pass": direct,
                "compat_local_alternate": r"""Resource\RabbitFX\Diffuse = ref ResourceAlbedo
run = CommandList\RabbitFX\SetTexturesVulkan""",
                "compat_local_invalid": direct,
                "compat_local_layout": r"""if $gain > 0
    Resource\RabbitFX\NormalMap = ref ResourceAlbedo
endif
run = CommandList\RabbitFX\SetTextures""",
                "compat_local_isolation": direct + r"""
if ps->material_slot(diffuse) == -1
    Resource\RabbitFX\Diffuse = ref ResourceAlbedo
    run = CommandList\Other\Apply
else
    material_textures = null
endif""",
                "compat_no_layout": r"""ps-t2 = ref ResourceRed
Resource\RabbitFX\Diffuse = ref ResourceGreen
run = CommandList\RabbitFX\SetTextures""",
                "compat_conflict": direct,
                "compat_provider": direct,
                "automatic_disabled": "material = MaterialBody",
                "automatic_no_params": "material = MaterialBody",
                "invalid_roles": "run = CommandListLayout\nmaterial_textures = MaterialResolved",
                "sample_cache": "material_textures = MaterialFirst",
                "sample_offset": "material_textures = MaterialFirst",
                "sample_output": "material_textures = MaterialFirst",
                "compat_effect_consumed": r"""run = CommandList\RabbitFX\SetTextures
Resource\RabbitFX\GlowMap = ref ResourceGreen
run = CommandListChild
run = CommandList\RabbitFX\Run""",
                "compat_clear_efmi": clear,
                "compat_clear_wwmi": clear,
                "wwmi_pass": fr"""ps-t{slot} = null
material_textures = MaterialCharacter
if ps->material_pass(TextureLayout\WWMI_Materials\Character) != 1718.1
    material_textures = null
endif""",
                "compat_wwmi_pass": fr"""ps-t{slot} = null
Resource\RabbitFX\Diffuse = ref ResourceAlbedo
run = CommandList\RabbitFX\SetTextures
if ps != $\RabbitFX\RabbitFXID
    material_textures = null
endif""",
                "split_pass": fr"""ps-t{slot} = null
if ps->material_pass(TextureLayout\WWMI_Materials\Character) == 1718.1
    run = CommandListChild
endif""",
                "compat_effect_nested": r"""run = CommandList\RabbitFX\SetTextures
$\RabbitFX\brightness = 3
Resource\RabbitFX\GlowMap = ref ResourceFaint
if $gain < 0
    run = CommandList\RabbitFX\Run
endif
run = CommandListChild""",
                "compat_wwmi_reset": r"""$\RabbitFX\brightness = 0
Resource\RabbitFX\GlowMap = ref ResourceRed
run = CommandList\RabbitFX\Run
run = CommandList\RabbitFX\Clear
Resource\RabbitFX\GlowMap = ref ResourceGreen
run = CommandList\RabbitFX\Run""",
                "compat_slot_clear": r"""Resource\RabbitFX\Diffuse = ref ResourceAlbedo
run = CommandList\RabbitFX\SetTextures
material_textures = null
if $\RabbitFX\vk_diffuse >= 0
    handling = skip
endif""",
                "compat_numeric": r"""Resource\RabbitFX\Weave = ref ResourceAlbedo
run = CommandList\RabbitFX\SetTextures
if ps != 42 || 4.2e1 != ps
    material_textures = null
endif
if ps == 42
    handling = skip
endif""",
                "compat_custom": fr"""Resource\RabbitFX\Weave = ref ResourceAlbedo
run = CommandList\RabbitFX\SetTextures
if ps != $\RabbitFX\surface || $\RabbitFX\woven != {slot} || $\RabbitFX\trim_slot != -1
    material_textures = null
endif""",
                "compat_package": r"""if ps == 42
    run = CommandListBindFabric
endif

[CommandListBindFabric]
Resource\RabbitFX\Weave = ref ResourceAlbedo
run = CommandList\RabbitFX\SetTextures""",
                "compat_layout_reject": direct,
                "compat_bad_material": r"""if ps == 42
    Resource\RabbitFX\GlowMap = ref ResourceGreen
    run = CommandList\RabbitFX\Run
    ps-t3 = ref ResourceGreen
endif""",
                "compat_direct": direct,
                "compat_fork": direct,
                "compat_combined": r"""Resource\RabbitFX\GlowMap = ref ResourceGreen
Resource\RabbitFX\FXMap = ref ResourceMask
run = CommandList\RabbitFX\Run""",
                "compat_conditional_mask": r"""Resource\RabbitFX\GlowMap = ref ResourceGreen
if $gain < 0
    Resource\RabbitFX\FXMap = ref ResourceMask
endif
run = CommandList\RabbitFX\Run""",
                "compat_mask_empty": r"""Resource\RabbitFX\GlowMap = ref ResourceGreen
Resource\RabbitFX\FXMap = null
run = CommandList\RabbitFX\Run""",
                "other_set": "ResourceSelectedDiffuse = ref ResourceAlbedo\nmaterial_textures = MaterialVulkan",
                "repeated_helper": "ResourceSelectedDiffuse = ref ResourceAlbedo\n" + (
                    "material_textures = MaterialVulkan\n" if api == "vk" else "material_textures = MaterialHelper\n") * 2,
                "compat_helper": "Resource\\RabbitFX\\Diffuse = ref ResourceAlbedo\n" + f"run = CommandList\\RabbitFX\\{helper}\n" * 2,
                "slot_override": """material_textures = MaterialDiffuseMask
if ps->material_slot(diffuse) >= 0
    ps-t[ps->material_slot(diffuse)] = ref ResourceAlbedo
endif""",
                "compat_role": r"""Resource\RabbitFX\Diffuse = ref ResourceMask
run = CommandList\RabbitFX\SetTextures
if $\RabbitFX\vk_diffuse >= 0
    ps-t[$\RabbitFX\vk_diffuse] = ref ResourceAlbedo
endif""",
                "compat_forward": forward,
                "forward": "run = CommandListChoose\nrun = CommandListBind",
                "forward_clear": "run = CommandListChoose\nrun = CommandListBind\nrun = CommandListBind",
                "compat_nested_clear": r"""Resource\RabbitFX\Diffuse = ref ResourceAlbedo
run = CommandListChild
run = CommandList\RabbitFX\SetTextures""",
                "compat_branch": r"""Resource\RabbitFX\Diffuse = ref ResourceAlbedo
if $gain < 0
    run = CommandList\RabbitFX\SetTextures
else
    run = CommandList\RabbitFX\SetTextures
endif""",
                "compat_effect_branch": r"""run = CommandList\RabbitFX\SetTextures
$\RabbitFX\brightness = 3
Resource\RabbitFX\GlowMap = ref ResourceFaint
if $gain < 0
    run = CommandList\RabbitFX\Run
else
    run = CommandList\RabbitFX\Run
endif""",
                "compat_forward_clear": forward + "\n" + r"run = CommandList\RabbitFX\SetTextures",
                "compat_optional": r"""Resource\RabbitFX\Diffuse = ref ResourceAlbedo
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
                "compat_color": legacy,
                "color_variable": red + "material_color = MaterialVariableColor",
                "compat_color_reset": legacy + "\n" + r"run = CommandList\RabbitFX\Clear",
                "original": "",
                "physical": f"ps-t{slot} = ref ResourceAlbedo",
                "profile_pair": "material_textures = MaterialProfilePair",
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
                "bias_special": "material_textures = MaterialSpecial",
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
                "compat_wwmi_eye": r"""if ps == $\RabbitFX\RabbitFXID
    Resource\RabbitFX\Diffuse = ref ResourceGreen
    run = CommandList\RabbitFX\SetTextures
endif""",
                "wwmi_eye": r"""if ps->material_pass(TextureLayout\WWMI_Materials\Character) == 1718.1
    material_textures = MaterialCharacter
endif""",
                "efmi_clipped": r"""if ps->material_pass(TextureLayout\EFMI_Materials\Character) == 1718.1
    material_textures = MaterialCharacter
endif""",
                "efmi_shadow": r"""if ps->material_pass(TextureLayout\EFMI_Materials\Character) == 1718.2
    material_textures = MaterialCharacter
endif""",
                "compat_efmi_compound": r"""if (ps==$\RabbitFX\RabbitFXMain) || (ps==1718.2 && $gain > 0)
    Resource\RabbitFX\DiscardMap = ref ResourceGreen
    run = CommandList\RabbitFX\SetTextures
endif""",
                "efmi_pending": r"""ps-t0 = ref ResourceGreen
ResourcePendingGlow = ref ResourceGreen
if ps->material_pass(TextureLayout\EFMI_Materials\Character) == 1718.2
    material_effects = MaterialCharacterGlow
    ResourcePendingGlow = null
    handling = skip
endif""",
                "compat_efmi": r"""if ps == 1718.2
    Resource\RabbitFX\DiscardMap = ref ResourceGreen
    run = CommandList\RabbitFX\SetTextures
endif""",
                "bias_guard": r"""if ps->material_pass(TextureLayout\Surface\Rain) == 11.1 && DRAW_TYPE > 0
    material_textures = MaterialRain
elif ps->material_pass(TextureLayout\Surface\Rain) == 11.2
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
                "signal_expire": """capture_emission = EmissionSourceGame
expire_emission = EmissionSourceGame
material_effects = MaterialGame""",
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
                "faint_bloom": "material_effects = MaterialFaintBloom",
                "occupied": "ps-t90 = ref ResourceAlbedo\nmaterial_effects = MaterialMask",
                "hue": "material = MaterialHue",
                "maximum": "material = MaterialMax",
                "max_zero": "material = MaterialMaxZero",
                "add_zero": "material = MaterialAddZero",
                "discard_map": """material_effects = MaterialVariableGlow
material_effects = null
material_textures = MaterialDiscard""",
                "resolved_slots": "run = CommandListLayout\nmaterial_textures = MaterialResolved",
                "inactive_glow": "material_effects = MaterialInactiveGlow",
                "slot_copy": """$selected = 85
if $selected >= 0
    ps-t[$selected] = ref ResourceAlbedo
    ResourceSelectedDiffuse = ref ps-t85
    run = CommandListBind
endif""",
                "variable_blend": "material_effects = MaterialVariableBlend",
                "interpolated_hsv": "material_effects = MaterialInterpolated",
                "variable_glow": "material_effects = MaterialVariableGlow",
                "scaled_effect": "material_effects = MaterialScaled",
                "compat_blend": r"""$\RabbitFX\BLENDMODE = $gain
Resource\RabbitFX\GlowMap = ref ResourceGreen
run = CommandList\RabbitFX\Run""",
                "compat_hsv": r"""$\RabbitFX\h = 240
$\RabbitFX\s = 0
$\RabbitFX\v = -100
$\RabbitFX\brightness = 2
$\RabbitFX\interpolate = 0.5
Resource\RabbitFX\GlowMap = ref ResourceRed
run = CommandList\RabbitFX\Run""",
                "compat_effect": r"""$\RabbitFX\brightness = 3
Resource\RabbitFX\GlowMap = ref ResourceFaint
run = CommandList\RabbitFX\Run""",
                "conditional": """if DRAW_TYPE > 0
    ResourceSelectedDiffuse = ref ResourceAlbedo
else
    ResourceSelectedDiffuse = ref ResourceEmpty
endif
run = CommandListBind""",
            }
            if "signal" in case:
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

[MaterialProfilePair]
layout = TextureLayout\Surface\Body
material_map = ResourceAlbedo
lightmap = ResourceEmpty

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
            if case in ("compat_zzmi_toon", "compat_zzmi_secondary"):
                text(mods / "other.ini", """namespace = Other
[ResourceGlow]
filename = green.dds
[MaterialUnused]
emission = ResourceGlow
""")
            if zzmi:
                text(mods / "case.ini", f"""namespace = Sample
[ResourceFaint]
filename = faint.dds

{trigger}
{commands["compat_effect"]}
{draw if api == "vk" else ""}
""")
            else:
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

[ResourceSelectedDiffuse]
[ResourceSelectedNormal]
[ResourcePendingGlow]

[MaterialSelection]
diffuse = ResourceSelectedDiffuse optional
normal = ResourceSelectedNormal optional

[CommandListBind]
material_textures = MaterialSelection
ResourceSelectedDiffuse = null
ResourceSelectedNormal = null

[MaterialVulkan]
condition = ps->srv_set(ps->srv_sampled(0)) == 1
diffuse = ResourceSelectedDiffuse optional

[MaterialHelper]
diffuse = ResourceSelectedDiffuse optional
diffuse_slot = ps->srv_sampled(0)

[MaterialDiffuseMask]
diffuse = ResourceMask

[MaterialDiscard]
discard_map = ResourceAlbedo
discard_map_slot = ps->srv_sampled(0)

[MaterialResolved]
condition = $selected >= 0
material_map = ResourceAlbedo
material_map_slot = $selected
normal = ResourceEmpty
normal_slot = -1

[MaterialInactiveGlow]
condition = $gain < 0
emission = ResourceGreen

[MaterialVariableGlow]
emission = ResourceFaint
brightness = $gain

[MaterialFaintBloom]
emission = ResourceFaint
brightness = 0.25

[MaterialVariableBlend]
emission = ResourceGreen
emission_blend = $gain != 0

[MaterialInterpolated]
emission = ResourceRed
brightness = 2
hue = 240
value = -100
interpolate = 0.5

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
{commands[case]}
{draw if api == "vk" and case != "skip" else ""}
""")
            if case.startswith("compat_"):
                original = (mods / "case.ini").read_bytes()
            if case == "sample_cache":
                selection = "namespace = Sample\n[MaterialFirst]\nlayout = TextureLayoutSplit\n"
                text(mods / "selection.ini", selection + "first = ResourceGreen\n")
                shader_hash = fnv64((directory / "ps.bin").read_bytes())
                for _ in range(3):
                    execute(exe, options, directory)
                    if any((directory / "ShaderCache").rglob(f"{shader_hash}-*.bin")):
                        break
                else:
                    raise AssertionError("DX11: no cached pixel shader for the first sample")
                if (directory / "primary.rgba").read_bytes() != bytes([0, 255, 0, 255]) * 256:
                    raise AssertionError("DX11: first sample was not replaced")
                text(mods / "selection.ini", selection + "second = ResourceGreen\n")
            result = execute(exe, options, directory)
            if case.startswith("compat_") and ((mods / "case.ini").read_bytes() != original or list(mods.glob("*.bak"))):
                raise AssertionError(f"{case}: automatic compatibility changed files")
            if api == "vk":
                images[case] = next(line for line in result.splitlines() if line.startswith(b"picture checksum"))
            elif api == "dx11":
                primary = (directory / "primary.rgba").read_bytes()
                secondary = (directory / "secondary.rgba").read_bytes()
                images[case] = secondary if case.startswith("secondary") else primary
                if case == "sample_cache" and primary != bytes([255, 0, 0, 255]) * 256:
                    raise AssertionError("DX11: switching roles reused the wrong sample patch")
                if case == "compat_zzmi_toon":
                    if secondary != bytes([0, round(85 * (1 + 2 ** (-0.138346 * 3))), 0, 255]) * 256:
                        raise AssertionError("DX11: ZZMI toon pass lost RabbitFX bloom")
                if case in ("compat_zzmi_integer", "integer_target") and secondary != bytes([11, 22, 33, 44]) * 256:
                    raise AssertionError(f"DX11: {case} overwrote an integer output")
                if case in ("compat_zzmi_invalid", "compat_zzmi_empty") and secondary != bytes(16 * 16 * 4):
                    raise AssertionError(f"DX11: {case} enabled ZZMI bloom")
                if case == "bloom_primary" and secondary != bytes([0, 128, 0, 255]) * 256:
                    raise AssertionError("DX11: second target did not receive the independently scaled glow")
                if case == "faint_bloom":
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
        if api == "vk" and images["compat_zzmi_explicit"] == images["compat_zzmi_disabled"]:
            raise AssertionError("Vulkan: enabling ZZMI bloom must change the second output")
        if api == "dx11" and images["maximum"] in (images["original"], images["emission"], images["skip"]):
            raise AssertionError("DX11: maximum blend must combine red and green")
        if api == "dx11" and (images["secondary"] != images["emission"] or images["secondary_preserved"] != images["original"]):
            raise AssertionError("DX11: only the selected output should receive emission")
        differences = [f"{case} differs from {expected}" for expected, cases in comparisons.items()
                       for case in cases if images[case] != images[expected]]
        if differences:
            raise AssertionError(f"{api}: {', '.join(differences)}")
        print(f"{api}: texture selection, restoration, cutout, emission, color and compatibility passed")
    for api, reference in references.items():
        if reference:
            benchmark(out, api, reference)


if __name__ == "__main__":
    main()
