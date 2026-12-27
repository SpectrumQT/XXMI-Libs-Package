"""Compare material and translated shader commands with direct bindings on the same draws."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from threading import Barrier
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import time

from check import execute, fnv64, text


VK_TRIGGER = """[ShaderRegexMaterial]
shader_model = {stage}_5_0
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
    "original": ("restore", "invalid", "inactive", "opaque", "reset", "zero", "clear", "threshold",
                 "overwritten", "unavailable_uv", "unavailable_target", "occupied", "max_zero", "add_zero",
                 "inactive_glow", "bloom_missing", "bloom_masked", "bloom_reset", "profile_inactive",
                 "profile_restore", "profile_invalid", "forward_clear", "profile_role_clear",
                 "profile_collision", "profile_absent", "signal_empty", "signal_clear", "signal_missing",
                 "automatic_disabled", "indirect_output"),
    "physical": ("automatic", "expression", "conditional", "retained", "discard_map", "resolved_slots",
                 "slot_copy", "profile_pair", "profile_refresh", "slot_override", "forward", "repeated_helper",
                 "profile_role", "wwmi_pass", "split_pass"),
    "skip": ("cutout", "combined", "threshold_high", "bloom_missing_cutout", "profile_effect",
             "signal_cutout"),
    "emission": ("scaled", "scaled_effect", "tint", "hue", "interpolated_hsv", "variable_glow",
                 "bloom_primary", "signal_rgb", "signal_restore", "signal_shift", "signal_buffer",
                 "signal_expire"),
    "maximum": ("variable_blend",),
    "yellow": ("signal_max",),
    "bias_reference": ("bias_layout", "bias_guard", "bias_reset", "bias_inactive"),
    "bias_partial": ("bias_first", "bias_special"),
    "bias_discard": ("bias_pair", "bias_mixed"),
    "direct_reference": ("direct_sample",),
    "half": ("bloom_secondary", "signal_strength", "signal_response"),
    "color_green": ("color_shift", "color_replacement", "color_variable", "color_keep"),
    "color_red": ("color_masked", "color_zero", "color_reset", "color_missing"),
}


@contextmanager
def paused_harness(command, directory):
    with subprocess.Popen(command, cwd=directory, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
        try:
            if not any(line.strip() == b"sync" for line in process.stdout):
                raise AssertionError(f"{command[0]} exited before synchronization")
            yield
            process.communicate(b"\n", timeout=90)
            if process.returncode:
                raise subprocess.CalledProcessError(process.returncode, command)
        finally:
            if process.poll() is None:
                process.kill()


def observation_sources(assembler, out, api):
    for name, first, a, b in (("left", 0, "0.25", "0.75"), ("right", 1, "0.75", "0.25"), ("other", 0, "0.5", "0.75")):
        source = out / f"{api}-{name}.txt"
        text(source, f"""// Input signature:
//
// Name                 Index   Mask Register SysValue  Format   Used
// -------------------- ----- ------ -------- -------- ------- ------
// TEXCOORD                 0   xy          0     NONE   float   xy
//
// Output signature:
//
// Name                 Index   Mask Register SysValue  Format   Used
// -------------------- ----- ------ -------- -------- ------- ------
// SV_Target                0   xyzw        0   TARGET   float   xyzw
//
ps_5_0
dcl_globalFlags refactoringAllowed
dcl_sampler s0, mode_default
dcl_resource_texture2d (float,float,float,float) t0
dcl_resource_texture2d (float,float,float,float) t1
dcl_input_ps linear sample v0.xy
dcl_output o0.xyzw
dcl_temps 2
sample_indexable(texture2d)(float,float,float,float) r0.xyzw, v0.xyxx, t{first}.xyzw, s0
mul r0.xyzw, r0.xyzw, l({a}, {a}, {a}, {a})
sample_indexable(texture2d)(float,float,float,float) r1.xyzw, v0.xyxx, t{1-first}.xyzw, s0
mad o0.xyzw, r1.xyzw, l({b}, {b}, {b}, {b}), r0.xyzw
ret
""")
        execute(assembler, ["-a", source.name], out)
    base = 2 if api == "dxil" else 0
    second, mask, third = ("TEXCOORD", "xy", "COLOR") if api == "dxil" else ("COLOR", "xyzw", "BLENDINDICES")
    for name in ("split", "packed", "different", "selected", "indexed"):
        conditional = name in ("selected", "indexed")
        z, accumulator = ("r1.z", "r4") if name == "packed" else ("r2.x", "r1")
        position = "xyzw" if name == "different" else "xyz"
        source = out / f"{api}-{name}.txt"
        if conditional:
            mask3 = "xyw" if name == "indexed" else "xyz"
            index = "r1.z" if name == "indexed" else "r4.x"
            components = "xyxz" if name == "indexed" else "xyzx"
            tail = f"""mov r2.x, cb0[{index} + 0].w
mov r2.y, cb0[{index} + 1].w
mov r2.z, cb0[{index} + 2].w
mov r2.w, cb0[{index} + 3].w
dp4 r2.y, r2.xyzw, r0.xyzw
"""
            adjust = ("add r3.y, r3.y, l(0.125000)" if name == "indexed" else
                      "add r4.y, r3.z, -r0.z\nadd r3.y, r3.y, r4.y")
            transform = f"""dp4 r2.x, cb0[{base}].xyzw, r0.xyzw
dp4 r2.y, cb0[{base + 1}].xyzw, r0.xyzw
dp4 r2.z, cb0[{base + 2}].xyzw, r0.xyzw
mov {index}, cb0[{base + 4}].x
lt r3.x, cb0[1].x, l(0.000000)
movc r1.{mask3}, r3.xxxx, l(0,0,0,0), r2.{components}"""
            z, accumulator = "r1." + mask3[-1], "r3"
        else:
            transform = f"""dp4 r1.x, cb0[{base}].xyzw, r0.xyzw
dp4 r1.y, cb0[{base + 1}].xyzw, r0.xyzw
dp4 {z}, cb0[{base + 2}].xyzw, r0.xyzw
dp4 r2.y, cb0[{base + 3}].xyzw, r0.xyzw"""
            tail, adjust = "", ""
        text(source, f"""// Input signature:
//
// Name                 Index   Mask Register SysValue  Format   Used
// -------------------- ----- ------ -------- -------- ------- ------
// POSITION                 0   {position:<4}        0     NONE   float   xyz
// {second:<20}     0   {mask:<4}        1     NONE   float   {mask}
// {third:<20}     0   xyzw        2     NONE   float   xyzw
//
// Output signature:
//
// Name                 Index   Mask Register SysValue  Format   Used
// -------------------- ----- ------ -------- -------- ------- ------
// SV_POSITION              0   xyzw        0      POS   float   xyzw
// TEXCOORD                 0   xy          1     NONE   float   xy
// COLOR                    0   xyzw        2     NONE   float   xyzw
//
vs_5_0
dcl_globalFlags refactoringAllowed
dcl_constantbuffer CB0[{base + 8}], {"dynamicIndexed" if conditional else "immediateIndexed"}
dcl_input v0.xyz
dcl_input v1.{mask}
dcl_input v2.xyzw
dcl_output_siv o0.xyzw, position
dcl_output o1.xy
dcl_output o2.xyzw
dcl_temps 5
mad r0.xy, v0.xyxx, cb0[0].zwzz, cb0[0].xyxx
mov r0.z, v0.z
mov r0.w, l(1.000000)
{transform}
mul r3.xyzw, r1.yyyy, cb0[{base + 1}].xyzw
mad {accumulator}.xyzw, cb0[{base}].xyzw, r1.xxxx, r3.xyzw
mad r3.xyzw, cb0[{base + 2}].xyzw, {z}{z[-1] * 3}, {accumulator}.xyzw
{tail}mad r3.xyzw, cb0[{base + 3}].xyzw, r2.yyyy, r3.xyzw
{adjust}
mov o0.xyz, r3.xyzx
add o0.w, r3.w, l(1.000000)
mov o1.xy, v1.xyxx
mov o2.xyzw, v2.xyzw
ret
""")
        execute(assembler, ["-a", source.name], out)

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True, help="shader-scope harness")
    parser.add_argument("--dll", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--assembler", type=Path, help="path to cmd_Decompiler.exe for DX11 vertex fixtures")
    parser.add_argument("--api", choices=["dx11", "dxbc", "dxil", "vk"], nargs="+",
                        default=["dx11", "dxbc", "dxil", "vk"])
    args = parser.parse_args()
    harness = Path(__file__).resolve().parents[1]
    dependencies = harness.parents[1] / "Dependencies"
    materials = harness.parents[1] / "docs/ini-language-extensions/materials"
    out = args.output.resolve()
    out.mkdir(parents=True)
    scope = args.exe.resolve()
    if any(api in ("dx11", "dxil", "vk") for api in args.api):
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
            comparisons["original"] += ("other_set",)
        if api in ("dxil", "dxbc"):
            comparisons["color_second_green"] = ("color_second_shift",)
        if api == "dxil":
            comparisons["direct_reference"] += ("direct_reordered",)
            comparisons["emission"] += ("direct_reordered_glow",)
            comparisons["direct_gradient"] = ("direct_reordered_gradient",)
        if api != "dxbc":
            comparisons["color_green"] += ("color_preceding",)
        if api == "dx11":
            comparisons["original"] += ("no_policy",)
            comparisons["skip"] += ("efmi_pending", "chain_apply")
            comparisons["original"] += ("chain_rollback",)
            comparisons["physical"] += ("efmi_shadow", "efmi_clipped", "wwmi_eye", "branch_pair",
                                        "branch_direct", "sample_offset", "sample_output",
                                        "automatic_no_params", "invalid_roles", "policy_role",
                                        "explicit_no_policy")
            comparisons["emission"] += ("signal_retained", "direct_glow")
        if api in ("dxil", "vk"):
            comparisons["modulated_vertex_reference"] = ("modulated_vertex_offset", "modulated_vertex_buffer",
                                                         "modulated_translate_on", "modulated_translate_chain", "modulated_dot_on",
                                                         "modulated_product_split", "modulated_product_packed",
                                                         "modulated_product_selected")
            observation_sources((args.assembler or harness.parents[1] / "x64/Release/cmd_Decompiler.exe").resolve(), out, api)
            if api == "dxil":
                comparisons["modulated_vertex_reference"] += ("modulated_dot_shared", "modulated_product_indexed",
                                                              "modulated_product_indexed_y")
            comparisons["modulated_rotate_reference"] = ("modulated_rotate_vector", "modulated_rotate_split")
            comparisons["emission"] += ("translated_tint", "translated_math", "translated_bits", "translated_offset", "translated_dead",
                                        "translated_cube", "translated_array", "translated_buffer", "translated_raw",
                                        "translated_raw_dynamic", "inferred_normal")
            comparisons["emission"] += ("translated_raw_write", "translated_raw_clear")
            comparisons["color_red"] += ("translated_raw_unaligned", "translated_raw_atomic", "translated_raw_preserve")
            comparisons["original"] += ("ambiguous_normal",)
            comparisons["direct_source_gradient"] = ("direct_inferred_gradient", "modulated_inferred_gradient", "direct_update_gradient")
            comparisons["direct_reference"] += ("direct_flow_live", "direct_flow_dead", "direct_flow_invalid", "direct_flow_separate",
                                                "direct_flow_resources", "direct_flow_inherit", "direct_flow_unused", "direct_flow_shadow",
                                                "direct_flow_branch_bound", "direct_flow_branch_missing", "direct_flow_branch_dead",
                                                "direct_flow_branch_rollback", "direct_flow_type_uint", "direct_flow_type_mask",
                                                "direct_flow_type_bound", "direct_flow_type_empty", "direct_flow_raw")
            comparisons["direct_reference"] += ("direct_projected_write", "direct_projected_read")
            comparisons["bias_reference"] += ("bias_inferred", "bias_override_ambiguous")
            comparisons["bias_partial"] += ("bias_override_level",)
            comparisons["uv_reference_gradient"] = ("uv_auto_gradient",)
            comparisons["uv_original"] = ("uv_unbound", "uv_wrong_sign", "uv_changed")
            comparisons["decode_green"] = ("decode_auto", "decode_blue")
            comparisons["decode_red"] = ("decode_unbound",)
            comparisons["pair_both"] = ("pair_sequence", "pair_auto", "pair_blend_swap", "pair_dynamic_auto", "pair_repeat_both",
                                        "pair_repeat_ordered", "pair_scaled_ordered", "pair_sequence_same", "pair_sequence_distinct",
                                        "pair_repeat_requires")
            comparisons["skip"] += ("pair_sequence_mask",)
            comparisons["pair_green"] = ("pair_sequence_color", "pair_blend_sources", "pair_scaled_edit")
            comparisons["pair_red_blue"] = ("pair_blend_wrong_weight", "pair_blend_fixed", "pair_repeat_swap", "pair_sequence_wildcard")
            comparisons["pair_red_blue"] += ("pair_repeat_excludes",)
            comparisons["pair_first"] = ("pair_sequence_unbound", "pair_sequence_off", "pair_unbound", "pair_update", "pair_dynamic_update", "pair_repeat_edit")
            comparisons["pair_first"] += ("pair_update_observed", "pair_swap_observed")
            comparisons["pair_first"] += ("pair_original_format",)
            comparisons["pair_second"] = ("pair_update_right", "pair_update_order")
            comparisons["pair_original"] = ("pair_sequence_invalid", "pair_sequence_wrong_gate", "pair_invalid_second", "pair_update_ambiguous", "pair_dynamic_same",
                                            "pair_dynamic_wrong_row", "pair_dynamic_changed_bias", "pair_repeat_ambiguous",
                                            "pair_scaled_wrong_lane", "pair_sequence_alias", "pair_sequence_hidden",
                                            "pair_sequence_removed", "pair_sequence_duplicate", "pair_sequence_bounded")
            comparisons["pair_original"] += ("pair_update_conflict", "pair_update_evicted", "pair_swap_mismatch")
            comparisons["pair_original"] += ("pair_repeat_missing",)
            comparisons["modulated_blue"] = ("modulated_chain_both", "modulated_chain_only", "modulated_chain_mapped",
                                             "modulated_chain_callback", "modulated_chain_reverse",
                                             "modulated_alias", "modulated_alias_direct", "modulated_alias_callback",
                                             "modulated_update_order", "modulated_update_alias", "modulated_update_conflict")
            comparisons["modulated_green"] = ("modulated_override", "modulated_auto", "modulated_update", "modulated_chain_unbound",
                                              "modulated_chain_invalid", "modulated_alias_unbound", "modulated_alias_lane",
                                              "modulated_update_exclusive")
            comparisons["modulated_red"] = ("modulated_vertex_wrong_lane", "modulated_vertex_ambiguous",
                                            "modulated_translate_off", "modulated_translate_wrong_row",
                                            "modulated_translate_parallel", "modulated_translate_last",
                                            "modulated_dot_swapped", "modulated_dot_missing_row",
                                            "modulated_product_missing", "modulated_product_conflict",
                                            "modulated_product_different", "modulated_product_cross_lane",
                                            "modulated_product_wrong_layout",
                                            "modulated_rotate_off", "modulated_rotate_missing", "modulated_rotate_duplicate",
                                            "modulated_rotate_other_slot", "modulated_update_off", "modulated_update_fixed",
                                            "modulated_chain_reverse_three",
                                            "modulated_unbound", "modulated_changed_uv", "modulated_wrong_input", "modulated_fixed_temp",
                                            "modulated_chain_empty", "modulated_chain_missing", "modulated_alias_overwritten",
                                            "modulated_alias_reset", "modulated_alias_callback_switch")
            if api == "dxil":
                comparisons["emission"] += ("translated_optional",)
            else:
                comparisons["emission"] += ("projected",)
                comparisons["original"] += ("projected_missing", "translated_multi")
            comparisons["skip"] += ("translated_clip", "translated_kill", "translated_offset_rg", "ir_chain_kill")
            comparisons["skip"] += ("header_clip", "header_chain")
            comparisons["pair_original"] += ("guard_limit", "guard_both", "guard_threshold")
            comparisons["pair_green"] += ("guard_limit_off", "guard_discard", "guard_unproven", "guard_wrong_threshold")
            comparisons["skip"] += ("guard_discard_off", "limits_partial", "dither_off", "dither_mask", "dither_invalid")
            comparisons["pair_green"] += ("offset_on",)
            comparisons["skip"] += ("offset_off", "offset_first", "offset_second", "offset_invalid")
            comparisons["pair_green"] += ("dither_on", "dither_pass", "dither_routed")
            comparisons["pair_original"] += ("predicate_first", "combined_apply", "prior_free", "prior_bounded")
            comparisons["pair_original"] += ("view_relative", "view_packed")
            comparisons["pair_green"] += ("view_ambiguous", "view_unmatched", "view_wrong_axis", "view_incomplete", "view_no_init")
            comparisons["pair_original"] += ("limits_both", "unit_capture", "matrix_capture", "matrix_repeat", "matrix_mask", "matrix_levels", "matrix_defined")
            comparisons["pair_green"] += ("limits_off", "limits_unknown", "unit_wrong_bound", "unit_tie", "unit_unbound", "matrix_unnormalized", "matrix_wrong_row", "matrix_tie", "matrix_unbound", "matrix_undefined")
            comparisons["pair_green"] += ("prior_missing", "prior_off", "prior_conflict", "prior_changed")
            comparisons["pair_green"] += ("combined_keep", "combined_wrong_clip")
            comparisons["skip"] += ("combined_off", "combined_wrong_limit", "combined_missing_middle")
            comparisons["skip"] += ("predicate_off", "predicate_second", "predicate_wrong_lane", "predicate_ambiguous")
            comparisons["original"] += ("header_keep", "header_missing_sampler", "header_changed")
            comparisons["emission"] += ("ir_chain_keep", "ir_chain_invalid", "outputs_primary")
            comparisons["original"] += ("outputs_missing",)
            comparisons["pair_original"] += ("outputs_capture", "outputs_packed")
            comparisons["pair_green"] += ("outputs_wrong_source", "outputs_conflict")
            if api == "dxil":
                comparisons["pair_green"] += ("outputs_out_of_range",)
            if api == "vk":
                comparisons["pair_first"] += ("pair_srgb",)
                comparisons["pair_original"] += ("unit_partial_output",)
                comparisons["pair_gap_reference"] = ("pair_sequence_gap",)
                comparisons["pair_gap_original"] = ("pair_sequence_reordered",)
                comparisons["emission"] += ("outputs_secondary",)
                comparisons["pair_green"] += ("outputs_capture_secondary",)
            comparisons["original"] += ("translated_off", "translated_keep", "translated_mip", "translated_cube_mismatch")
        cases = [*comparisons, *(name for group in comparisons.values() for name in group)]
        if api == "dx11":
            cases.extend(("secondary", "secondary_preserved", "faint_bloom", "sample_cache", "integer_target"))
        for case in cases:
            pair = case.startswith("pair_")
            observed = case in ("pair_update_observed", "pair_swap_observed", "pair_update_right", "pair_update_order",
                                "pair_update_conflict", "pair_update_evicted", "pair_swap_mismatch")
            direct_output = case.startswith("direct_")
            packed = case in ("outputs_packed", "outputs_conflict", "outputs_out_of_range")
            capture_outputs = packed or case in ("outputs_capture", "outputs_capture_secondary", "outputs_wrong_source")
            read_secondary = case in ("outputs_secondary", "outputs_capture_secondary")
            bias = "bias" in case
            color = "color" in case
            sample = 31 if case == "color_missing" else int(case.startswith("color_second"))
            bloom = case.startswith("bloom_") or case == "faint_bloom"
            target = {"unavailable_target": 7, "secondary": 1, "bloom_secondary": 1, "integer_target": 1}.get(case, 0)
            auxiliary = 7 if case.startswith("bloom_missing") else 1 - target if bloom else -1
            directory = out / f"{api}-{case}"
            mods = directory / "Mods"
            mods.mkdir(parents=True)
            if case.startswith("offset_"):
                update = r"-0.25${tail}" if case != "offset_invalid" else r"-0.25)\n"
                offset_rule = fr"""[ShaderRegexTrim.InsertDeclarations]
dcl_resource_texture1d (float,float,float,float) t120
[ShaderRegexTrim.Pattern]
(?<both>(?<head>\h*and.*\n\h*discard.*\n\h*mad.*l\()(?:.+)(?<tail>\)\n\h*lt.*\n\h*discard.*\n\h*and.*\n))
[ShaderRegexTrim.Pattern.Replace]
\nld_indexable(texture1d)(float,float,float,float) $flag.xyzw, l(181, 0), t120.yxzw\n
if_z $flag.y\n${{both}}else\n${{head}}{update}endif\n\n
"""
                text(mods / "offset.ini", "[ShaderRegexTrim]\nshader_model = ps_5_0\ntemps = flag\n" + offset_rule)
            elif case.startswith("dither_"):
                flag = "$unknown" if case == "dither_invalid" else "$flag"
                provider = fr"""namespace = Trim
[CommandListRun]
x181 = 1
[CommandListReset]
ps-t61 = null
w181 = 0
[ShaderRegexTrim]
shader_model = ps_5_0
filter_index = 127.5
pre z181 = 0
post run = CommandListReset
temps = flag size mask test
[ShaderRegexTrim.InsertDeclarations]
dcl_resource_texture1d (float,float,float,float) t120
dcl_resource_texture2d (float,float,float,float) t61
[ShaderRegexTrim.Pattern]
(?<head>dcl_immediateConstantBuffer.+\n(?:\h+\{{.+\n)+?dcl_constantbuffer.+\n(?:dcl_.*\n)*?dcl_input_ps linear (?<uv>v\d+)\.xy(?:.*\n)*?)(?<ops>mul .+\nlt .+\nif_nz .+\n\h*ftou .+\n\h*bfi .+\n\h*bfi .+\n\h*mad .+\n\h*lt .+\n)(?<kill>\h*discard_nz .+\n)(?<end>endif\nlt .+\nif_nz .+\n\h+sample_.+\n\h+sample_.+\n)
[ShaderRegexTrim.Pattern.Replace]
${{head}}ld_indexable(texture1d)(float,float,float,float) $flag.xyzw, l(181, 0), t120.xyzw\n
if_nz $flag.y\n
resinfo_indexable(texture2d)(float,float,float,float) $size.xyyy, l(0), t61.xyzw\n
mul $size.xyyy, $size.xyyy, ${{uv}}.xyyy\nmov $size.zw, l(0,0)\nftoi $size.xyyy, $size.xyyy\n
ld_aoffimmi_indexable(1,1,1)(texture2d)(float,float,float,float) $mask.xyzw, $size.xy, t61.xyzw\n
dp4 $test.x, $mask.xyzw, $mask.xyzw\nif_z $test.x\n
sample_indexable(texture2d)(float,float,float,float) $mask.xyzw, ${{uv}}.xy, t61.xyzw, s13\nendif\n
lt $test.x, $mask.x, l(1.0)\ndiscard_nz $test.x\nendif\n
${{ops}}ld_indexable(texture1d)(float,float,float,float) $flag.x, l(181, 0), t120.x\n
if_z {flag}.x\n${{kill}}endif\n${{end}}
""".encode()
                (mods / "dither.ini").write_bytes(provider)
            if case.startswith("limits_"):
                limits, updates = [], []
                for i, lane in enumerate("xy"):
                    row = "cb0[12]" if i and case == "limits_unknown" else f"${{row{i}}}"
                    limits.append(fr"(?<op{i}>min (?<dst{i}>r\d+\.[xyzw]), (?<row{i}>cb\d+\[\d+\])\.[xyzw], cb\d+\[\d+\]\.[xyzw]\n)")
                    updates.append(fr"${{op{i}}}ld_indexable(texture1d)(float,float,float,float) $flag.xyzw, l(181, 0), t120.xyzw\n"
                                   fr"if_nz $flag.{lane}\nftoi $count.x, l(0.0)\neq $count.y, {row}.y, l(0.0)\n"
                                   r"if_nz $count.y\niadd $count.x, $count.x, l(1)\nendif\nige $count.y, $count.x, l(1)\n"
                                   fr"if_nz $count.y\nmov ${{dst{i}}}, l(1.0)\nendif\nendif\n")
                text(mods / "limits.ini", fr"""[ShaderRegexLimits]
shader_model = ps_5_0
temps = flag count
[ShaderRegexLimits.InsertDeclarations]
dcl_resource_texture1d (float,float,float,float) t120
[ShaderRegexLimits.Pattern]
{''.join(limits)}(?<end>ret\n)
[ShaderRegexLimits.Pattern.Replace]
{''.join(updates)}${{end}}
""")
            if case.startswith("unit_"):
                bound = "0.25" if case == "unit_wrong_bound" else "0.125"
                if case == "unit_tie":
                    bound = r"0\.\d+"
                row = 6 if case == "unit_unbound" else 4
                text(mods / "unit.ini", fr"""[ShaderRegexUnit]
shader_model = ps_5_0
temps = copy view
[ShaderRegexUnit.Pattern]
(?<math>^dp3 .*\nmax .*l\({bound}\)\nrsq .*\nmul r\d+\.x, .*\nmul (?<n>r\d+)\.xyz, .*\n)(?<end>ret\n)
[ShaderRegexUnit.Pattern.Replace]
${{math}}mov $copy.xyz, ${{n}}.xyzx\nmul $view.xy, $copy.yyyy, cb0[3].xyxx\nmad $view.xy, cb0[2].xyxx, $copy.xxxx, $view.xyxx\nmad $view.xy, cb0[{row}].xyxx, $copy.zzzz, $view.xyxx\nge $view.x, $view.x, l(0.75)\nge $view.y, $view.y, l(1.8)\nand $view.x, $view.x, $view.y\nif_nz $view.x\nmov o0.xy, l(1.0, 0.0, 0.0, 0.0)\nendif\n${{end}}
""")
            if case.startswith("view_") and case != "view_no_init":
                target = 2 if case == "view_unmatched" else 1
                axis = "y" if case == "view_wrong_axis" else "x"
                offset = 4 if case == "view_incomplete" else 3
                text(mods / "basis.ini", fr"""[ShaderRegexBasis]
shader_model = ps_5_0
temps = row view
[ShaderRegexBasis.Pattern]
(?<prefix>dcl_constantbuffer CB0\[\d+\], \w+Indexed\n(?:dcl_.*\n)*?mov (?<p>r\d+)\.x, v\d+\.w\nmov \k<p>\.y, v\d+\.w\nmov \k<p>\.z, v\d+\.w\nadd r\d+\.xyz, -\k<p>\.xyzx, cb0\[(?<camera>\d+)\]\.xyzx\n)(?<store>mad o{target}\.xyz, (?<n>r\d+)\.xyzx, .+\n)
[ShaderRegexBasis.Pattern.Replace]
${{prefix}}mov $row.x, l(0)\niadd $row.x, $row.x, l(${{camera}})\n
mul $view.xy, ${{n}}.yyyy, cb0[$row.x + 2].xyxx\n
mad $view.xy, cb0[$row.x + 1].xyxx, ${{n}}.{axis*4}, $view.xyxx\n
mad $view.xy, cb0[$row.x + {offset}].xyxx, ${{n}}.zzzz, $view.xyxx\n${{store}}
""")
            if case.startswith(("matrix_", "view_")):
                first, middle, row = (r"\d+",) * 3 if case == "matrix_tie" else (2, 3, 5 if case == "matrix_wrong_row" else 4)
                capture = r"mov $view.xy, ${v}.xyxx\n"
                resource = ""
                if case == "matrix_mask":
                    resource = "dcl_resource_texture2d (float,float,float,float) t61"
                    capture += (r"sample_indexable(texture2d)(float,float,float,float) $mask.xyzw, v0.xyxx, t61.xyzw, s0\n"
                                r"mul $view.x, $view.x, $mask.y\n")
                elif case in ("matrix_defined", "matrix_undefined"):
                    resource = "dcl_resource_texture1d (float,float,float,float) t120"
                    capture += (r"ld_indexable(texture1d)(float,float,float,float) $mask.xyzw, l(181, 0), t120.xyzw\n"
                                r"if_nz $mask.x\nif_nz $mask.y\nadd $view.x, $view.x, $view.w\nendif\nendif\n")
                elif case == "matrix_levels":
                    resource = "dcl_resource_texturecube (float,float,float,float) t61"
                    capture += (r"resinfo_indexable(texturecube)(float,float,float,float)_uint $mask.xz, l(0), t61.yxwz\n"
                                r"utof $mask.xz, $mask.xxzx\neq $mask.x, $mask.x, l(8.0)\neq $mask.z, $mask.z, l(4.0)\n"
                                r"and $mask.x, $mask.x, $mask.z\nmovc $view.x, $mask.x, $view.x, l(0.0)\n")
                elif case == "matrix_repeat":
                    capture = (r"mul $view.xy, ${n}.yyyy, cb0[3].xyxx\nmad $view.xy, cb0[2].xyxx, ${n}.xxxx, $view.xyxx\n"
                               r"mad $view.xy, cb0[4].xyxx, ${n}.zzzz, $view.xyxx\n")
                elif case == "matrix_unbound":
                    capture += r"add $view.xy, $view.xyxx, cb0[1].xyxx\n"
                text(mods / "matrix.ini", fr"""[ShaderRegexTransform]
shader_model = ps_5_0
temps = view mask
[ShaderRegexTransform.InsertDeclarations]
{resource}
[ShaderRegexTransform.Pattern]
(?<rows>^mul (?<v>r\d+)\.xy, (?<n>r\d+)\.yyyy, cb0\[{middle}\]\.xyxx\nmad \k<v>\.xy, cb0\[{first}\]\.xyxx, \k<n>\.xxxx, \k<v>\.xyxx\nmad \k<v>\.xy, cb0\[{row}\]\.xyxx, \k<n>\.zzzz, \k<v>\.xyxx\n)(?<body>(?:.*\n)*?)(?<end>ret\n)
[ShaderRegexTransform.Pattern.Replace]
${{rows}}{capture}${{body}}ge $view.x, $view.x, l(0.75)\nlt $view.y, $view.y, l(2.1)\nand $view.x, $view.x, $view.y\nif_nz $view.x\nmov o0.xy, l(1.0, 0.0, 0.0, 0.0)\nendif\n${{end}}
""")
            if case.startswith("prior_"):
                text(mods / "prior.ini", r"""[ShaderRegexPrior]
shader_model = ps_5_0
temps = flag
[ShaderRegexPrior.InsertDeclarations]
dcl_resource_texture1d (float,float,float,float) t120
[ShaderRegexPrior.Pattern]
(?<limit>^min r\d+\.[xyzw], r\d+\.[xyzw], r\d+\.[xyzw]\n)(?=add .+l\(-0\.333000\)\nge .+l\(0\.000667\)\nand )
[ShaderRegexPrior.Pattern.Replace]
ld_indexable(texture1d)(float,float,float,float) $flag.xyzw, l(181, 0), t120.xyzw\n
if_z $flag.x\n${limit}endif\n
""")
            if case.startswith("combined_"):
                threshold = "002" if case == "combined_wrong_limit" else "001"
                bound = "2" if case == "combined_wrong_clip" else "1"
                middle = "" if case == "combined_missing_middle" else r"${middle}"
                text(mods / "combined.ini", fr"""[ShaderRegexCombined]
shader_model = ps_5_0
temps = flag
[ShaderRegexCombined.InsertDeclarations]
dcl_resource_texture1d (float,float,float,float) t120
[ShaderRegexCombined.Pattern]
(?<limit>^min (?<dst>r\d+\.[xyzw]), (?<left>r\d+\.[xyzw]), r\d+\.[xyzw]\n)
(?<middle>add .+l\(-0\.333000\)\nge .+l\(0\.{threshold}000\)\nand .+\n)
(?<clip>min (?<x>r\d+\.[xyzw]), r\d+\.[xyzw], l\({bound}\.000000\)\nmin (?<y>r\d+\.[xyzw]), \k<x>, r\d+\.[xyzw]\n
add (?<z>r\d+\.[xyzw]), \k<y>, l\(-0\.333000\)\nlt (?<test>r\d+\.[xyzw]), \k<z>, l\(0\.000000\)\ndiscard_nz \k<test>\n)
[ShaderRegexCombined.Pattern.Replace]
ld_indexable(texture1d)(float,float,float,float) $flag.x, l(181, 0), t120.x\n
if_nz $flag.x\nmov ${{dst}}, ${{left}}\n{middle}else\n
${{limit}}${{middle}}${{clip}}endif\n
""")
            if case.startswith("predicate_"):
                lane = "z" if case == "predicate_wrong_lane" else "y"
                selector = fr"(?<gate>^ge (?<test>r\d+\.[xyzw]), cb0\[1\]\.{lane}, l\(0\.500000\)\ndiscard_nz \k<test>\n)(?=discard_nz r\d+\.[xyzw]\n)"
                if case == "predicate_ambiguous":
                    selector = r"(?<gate>^discard_nz r\d+\.[xyzw]\n)"
                text(mods / "predicate.ini", fr"""[ShaderRegexGate]
shader_model = ps_5_0
temps = flag
[ShaderRegexGate.InsertDeclarations]
dcl_resource_texture1d (float,float,float,float) t120
[ShaderRegexGate.Pattern]
{selector}
[ShaderRegexGate.Pattern.Replace]
ld_indexable(texture1d)(float,float,float,float) $flag.x, l(181, 0), t120.x\n
if_z $flag.x\n${{gate}}endif\n
""")
            if case.startswith("guard_"):
                if case not in ("guard_discard", "guard_discard_off"):
                    fallback = "" if case == "guard_unproven" else r"mov ${dst}, ${left}\nelse\n"
                    suffix = ""
                    if case.endswith("_threshold"):
                        threshold = "002" if case == "guard_wrong_threshold" else "001"
                        suffix = (r"(?=add (?<value>r\d+\.[xyzw]), \k<dst>, l\(-0\.333000\)\n"
                                  fr"ge (?<test>r\d+\.[xyzw]), \k<value>, l\(0\.{threshold}000\)\nand r\d+\.[xyzw], \k<test>, )")
                    text(mods / "limit.ini", fr"""[ShaderRegexLimit]
shader_model = ps_5_0
temps = flag
[ShaderRegexLimit.InsertDeclarations]
dcl_resource_texture1d (float,float,float,float) t120
[ShaderRegexLimit.Pattern]
(?<limit>^min (?<dst>r\d+\.[xyzw]), (?<left>r\d+\.[xyzw]), r\d+\.[xyzw]\n){suffix}
[ShaderRegexLimit.Pattern.Replace]
ld_indexable(texture1d)(float,float,float,float) $flag.x, l(181, 0), t120.x\n
if_{'z' if not fallback else 'nz'} $flag.x\n{fallback}${{limit}}endif\n
""")
                if case in ("guard_discard", "guard_discard_off", "guard_both"):
                    text(mods / "discard.ini", r"""[ShaderRegexDiscard]
shader_model = ps_5_0
temps = flag
[ShaderRegexDiscard.InsertDeclarations]
dcl_resource_texture1d (float,float,float,float) t120
[ShaderRegexDiscard.Pattern]
(?<reject>^discard_nz r\d+\.[xyzw]\n)
[ShaderRegexDiscard.Pattern.Replace]
ld_indexable(texture1d)(float,float,float,float) $flag.x, l(181, 0), t120.x\n
if_z $flag.x\n${reject}endif\n
""")
            if case.startswith("translated_raw"):
                dynamic = case == "translated_raw_dynamic"
                offset = "$coord.x" if dynamic else "l(9)" if case == "translated_raw_unaligned" else "l(8)"
                address = (r"ld_indexable(texture1d)(float,float,float,float) $coord.x, l(163,0), t120.z\n"
                           r"ftou $coord.x, $coord.x\n" if dynamic else "")
                store = ""
                output = "mov o0.xyzw, $coord.xyzw"
                if case in ("translated_raw_write", "translated_raw_preserve", "translated_raw_clear"):
                    store = (r"ld_indexable(texture1d)(float,float,float,float) $flag.x, l(163,0), t120.z\n"
                             r"if_nz $flag.x\nstore_raw u5.xyzw, l(24), $coord.xyzw\n"
                             r"mov $coord.xyzw, l(1.0,0.0,0.0,1.0)\n"
                             r"else\nld_raw $coord.xyzw, l(24), u5.xyzw\nendif\n")
                    output = "movc o0.xyzw, $coord.yyyy, $coord.xyzw, o0.xyzw"
                    if case == "translated_raw_clear":
                        output = (r"add $coord.x, $coord.x, $coord.y\nif_z $coord.x\n"
                                  r"mov o0.xyzw, l(0.0,1.0,0.0,1.0)\nendif")
                elif case == "translated_raw_atomic":
                    store = r"atomic_iadd u5, l(0), l(1)\n"
                text(mods / "translate.ini", fr"""namespace = Raw
[ResourceWords]
type = RWBuffer
format = R32_FLOAT
data = 0 0 1 0 0 1 1 0 0 1

[ShaderRegexLookup]
shader_model = ps_5_0
temps = coord flag
[ShaderRegexLookup.InsertDeclarations]
dcl_uav_raw u5
dcl_resource_texture1d (float,float,float,float) t120
[ShaderRegexLookup.Pattern]
(?<ret>ret\n?)
[ShaderRegexLookup.Pattern.Replace]
{address}ld_raw $coord.xyzw, {offset}, u5.yxzw\n
{store}{output}\n
${{ret}}
""")
            if case in ("modulated_vertex_buffer", "translated_buffer"):
                text(mods / "vectors.ini", """namespace = Vectors
[ResourceValues]
type = Buffer
format = R32G32B32A32_FLOAT
data = 1 0 0 1  0 1 0 1  0 0 1 1  0 0 0.25 1

[ResourceScale]
type = Buffer
format = R32_FLOAT
data = 0 1 0 0
""")
                apply = (r"mov o0.xyzw, $coord.xyzw" if case == "translated_buffer"
                         else r"mul o0.xyzw, o0.xyzw, $coord.xxxx")
                text(mods / "translate.ini", fr"""[ShaderRegexLookup]
shader_model = ps_5_0
temps = coord
[ShaderRegexLookup.InsertDeclarations]
dcl_resource_buffer (float,float,float,float) t61
[ShaderRegexLookup.Pattern]
(?<ret>ret\n?)
[ShaderRegexLookup.Pattern.Replace]
ftou $coord.y, l(1.0)\n
ld_indexable(buffer)(float,float,float,float) $coord.xyzw, $coord.yyyy, t61.xyzw\n
{apply}\n
${{ret}}
""")
            if case.startswith("modulated_product_"):
                row = 3 if api == "dxil" else 1
                operand = "zzzz" if case == "modulated_product_cross_lane" else "xyzw"
                target = "y" if case == "modulated_product_indexed_y" else "yz"
                text(mods / "product.ini", fr"""[ShaderRegexProduct]
shader_model = vs_5_0
temps = shift
[ShaderRegexProduct.InsertDeclarations]
dcl_resource_texture1d (float,float,float,float) t120
[ShaderRegexProduct.Pattern]
(?<at>mul r\d+\.xyzw, (?<source>r\d+)\.yyyy, cb0\[{row}\]\.xyzw\n)
[ShaderRegexProduct.Pattern.Replace]
ld_indexable(texture1d)(float,float,float,float) ${{shift}}.xyzw, l(169,0), t120.xyzw\n
add ${{source}}.{target}, ${{source}}.{operand}, ${{shift}}.xxxx\n
${{at}}
""")
            if case.startswith("modulated_dot_"):
                params = 3 if case == "modulated_dot_shared" else 120
                row = 7 if api == "dxil" else 5
                source = 3 if api == "dxil" else 1
                if case == "modulated_dot_missing_row":
                    source = 25
                text(mods / "dot.ini", fr"""[ShaderRegexDot]
shader_model = vs_5_0
temps = shift
[ShaderRegexDot.Pattern]
(?<before>dp4 (?<world>r\d+)\.w, r\d+\.xyzw, r\d+\.xyzw\n)
(?<after>mov r\d+\.x, cb0\[{row}\]\.w\n)
[ShaderRegexDot.Pattern.Replace]
${{before}}
ld_indexable(texture1d)(float,float,float,float) ${{shift}}.xyzw, l(169,0), t{params}.xyzw\n
mad ${{world}}.y, ${{shift}}.x, cb0[{source}].y, ${{world}}.y\n
${{after}}
""")
            if case.startswith("modulated_translate_"):
                row = 2 if api == "dxil" else 7
                axis = 3 if api == "dxil" else 1
                if case == "modulated_translate_wrong_row":
                    axis += 1
                suffix = r"(?=ret\n)" if case == "modulated_translate_last" else ""
                text(mods / "translation.ini", fr"""[ShaderRegexTranslation]
shader_model = vs_5_0
temps = shift
[ShaderRegexTranslation.InsertDeclarations]
dcl_resource_texture1d (float,float,float,float) t120
[ShaderRegexTranslation.Pattern]
(?<before>add (?<world>r\d+)\.xyzw, (?<local>r\d+)\.xyzw, cb0\[{row}\]\.xyzw\n)
(?<after>mul r\d+\.xyzw, \k<world>\.yyyy, cb0\[{axis}\]\.xyzw\n){suffix}
[ShaderRegexTranslation.Pattern.Replace]
${{before}}
ld_indexable(texture1d)(float,float,float,float) ${{shift}}.xyzw, l(169,0), t120.xyzw\n
if_nz ${{shift}}.x\n
add ${{world}}.y, ${{world}}.y, ${{shift}}.x\n
add ${{local}}.y, ${{local}}.y, ${{shift}}.x\n
endif\n
${{after}}
""")
            if case.startswith("modulated_vertex_"):
                reference = case == "modulated_vertex_reference"
                lane = "x" if case == "modulated_vertex_wrong_lane" else "y"
                mapping = fr"add r3.xyw, -cb1[5].xyxz, cb2[3].xyxz\n@value r3.{lane}\nmov r3.w, r0.x"
                if not reference:
                    if case == "modulated_vertex_buffer":
                        dimension, register, address = "buffer", "t61", "l(3,0,0,0), t61.zxyw"
                    else:
                        dimension, register, address = "texture1d", "t120", "l(169,0), t120.xyzw"
                    provider = fr"""[ShaderRegexOffset]
shader_model = vs_5_0
temps = ini
[ShaderRegexOffset.InsertDeclarations]
dcl_resource_{dimension} (float,float,float,float) {register}
[ShaderRegexOffset.Pattern]
(?<before>add (?<pos>r\d+)\.xyw, -cb1\[5\]\.xyxz, cb\d+\[3\]\.xyxz\n)
(?<after>mov r\d+\.w, r\d+\.\w\n)
[ShaderRegexOffset.Pattern.Replace]
ld_indexable({dimension})(float,float,float,float) ${{ini}}.xyzw, {address}\n
${{before}}add ${{pos}}.y, ${{pos}}.y, ${{ini}}.x\n${{after}}
"""
                    text(mods / "offset.ini", provider)
                    if case == "modulated_vertex_ambiguous":
                        text(mods / "other.ini", provider)
                if api == "dxil":
                    projection = "" if reference else f"dx12_projection = {mapping}"
                    apply = (r"  %zz_shift = fadd float ${y}, 2.500000e-01\n${head}%zz_shift" if reference
                             else r"${head}@zz_value(${y})")
                    backend = fr"""dx12_match_registers = b0
{projection}
[ShaderRegexPosition.DxilPattern]
(?<head>^  call void @dx\.op\.storeOutput\.f32\(i32 5, i32 0, i32 0, i8 1, float )(?<y>%\d+)
[ShaderRegexPosition.DxilPattern.Replace]
{apply}
"""
                else:
                    projection = (r"""[ShaderRegexPosition.SpirvPatternA]
^@zz_globals$
[ShaderRegexPosition.SpirvPatternA.Replace]
%zz_delta = OpConstant %zz_float 0.25\n@zz_globals""" if reference else f"spirv_projection = {mapping}")
                    apply = (r"%zz_shift = OpFAdd %zz_float ${y} %zz_delta\n${head}%zz_shift" if reference
                             else r"${head}@zz_value(${y})")
                    backend = fr"""{projection}
[ShaderRegexPosition.SpirvPatternB]
(?<head>^%\d+ = OpCompositeConstruct %zz_v4float %\d+ )(?<y>%\d+)
[ShaderRegexPosition.SpirvPatternB.Replace]
{apply}
"""
                text(mods / "Mapping" / "position.ini", "[ShaderRegexPosition]\nshader_model = vs_5_0\n" + backend)
            if case.startswith("modulated_rotate_"):
                reference = case == "modulated_rotate_reference"
                split = case == "modulated_rotate_split"
                first = "r0.x" if split else "r3.x"
                second = first if case == "modulated_rotate_duplicate" else "r3.y"
                x = fr"@zz_value({first},${{x}})"
                y = r"${y}" if case == "modulated_rotate_missing" else fr"@zz_value({second},${{y}})"
                if not reference:
                    rotate = (r"mov $tmp.x, ${input}.x\nmov ${input}.x, ${pos}.y\nmov ${pos}.y, $tmp.x" if split
                              else r"mov ${pos}.xy, ${pos}.yxxx")
                    horizontal = r"${input}.x" if split else r"${pos}.x"
                    guard = (r"if_nz cb1[5].x" if split else
                             r"ld_indexable(texture1d)(float,float,float,float) $tmp.xyzw, l(169,0), t118.xyzw\nif_nz $tmp.x")
                    text(mods / "rotate.ini", fr"""[ShaderRegexRotate]
shader_model = vs_5_0
temps = tmp
[ShaderRegexRotate.Pattern]
(?<before>add (?<pos>r\d+)\.xyw, -cb1\[5\]\.xyxz, cb\d+\[3\]\.xyxz\n)
(?<after>mov r\d+\.w, (?<input>r\d+)\.x\n)
[ShaderRegexRotate.Pattern.Replace]
${{before}}{guard}\n
{rotate}\n
mov {horizontal}, -{horizontal}\n
endif\n${{after}}
""")
                operands = "r3.y, r0.x" if split else "r3.xy"
                mapping = fr"add r3.xyw, -cb1[5].xyxz, cb2[3].xyxz\n@value {operands}\nmov r3.w, r0.x"
                if api == "dxil":
                    projection = "" if reference else f"dx12_projection = {mapping}"
                    apply = (r"  %zz_neg = fsub float -0.000000e+00, ${y}\n${head}%zz_neg${mid}${x}" if reference
                             else fr"${{head}}{x}${{mid}}{y}")
                    if split:
                        apply = r"  %zz_dxbc_cb1_5_x = fadd float 0.000000e+00, 1.000000e+00\n" + apply
                    backend = fr"""dx12_match_registers = b0
{projection}
[ShaderRegexPosition.DxilPattern]
(?<head>^  call void @dx\.op\.storeOutput\.f32\(i32 5, i32 0, i32 0, i8 0, float )(?<x>%\d+)
(?<mid>\)[^\n]*\n  call void @dx\.op\.storeOutput\.f32\(i32 5, i32 0, i32 0, i8 1, float )(?<y>%\d+)
[ShaderRegexPosition.DxilPattern.Replace]
{apply}
"""
                else:
                    projection = "" if reference else f"spirv_projection = {mapping}"
                    apply = (r"%zz_neg = OpFNegate %zz_float ${y}\n${head}%zz_neg ${x}" if reference
                             else fr"${{head}}{x} {y}")
                    if split:
                        projection += r"""
temps = dxbc_cb1_5_x
[ShaderRegexPosition.SpirvPatternA]
^@zz_globals$
[ShaderRegexPosition.SpirvPatternA.Replace]
${dxbc_cb1_5_x} = OpConstant %zz_float 1\n@zz_globals"""
                    backend = fr"""{projection}
[ShaderRegexPosition.SpirvPatternB]
(?<head>^%\d+ = OpCompositeConstruct %zz_v4float )(?<x>%\d+) (?<y>%\d+)
[ShaderRegexPosition.SpirvPatternB.Replace]
{apply}
"""
                text(mods / "Mapping" / "position.ini", "[ShaderRegexPosition]\nshader_model = vs_5_0\n" + backend)
            if case in ("chain_apply", "chain_rollback"):
                guard = "discard_nz" if case == "chain_apply" else "discard_z"
                text(mods / "chain.ini", fr"""[ShaderRegexChain]
shader_model = ps_5_0
[ShaderRegexChain.PatternA]
(?<end>ret\n?)
[ShaderRegexChain.PatternA.Replace]
discard_nz l(1)\n${{end}}
[ShaderRegexChain.PatternB]
{guard} l\(1\)

[ShaderRegexFinal]
shader_model = ps_5_0
[ShaderRegexFinal.Pattern]
(?<end>ret\n?)
[ShaderRegexFinal.Pattern.Replace]
${{end}}
""")
            if case in ("uv_auto_gradient", "uv_unbound", "uv_wrong_sign", "uv_changed"):
                sign = "" if case == "uv_wrong_sign" else "-"
                coord = "v1.xyxx" if case == "uv_changed" else "${coord}"
                text(mods / "uv.ini", fr"""[ShaderRegexUV]
shader_model = ps_5_0
temps = size
[ShaderRegexUV.InsertDeclarations]
dcl_resource_texture2d (float,float,float,float) t61
[ShaderRegexUV.Pattern]
^(?<offset>mad (?<uv>r\d+)\.zw, {sign}\k<uv>\.zzzw, r\d+\.(?:zzzz|wwww), v\d+\.xxxy\n)
(?<original>(?<head>sample_indexable\(texture2d\)\(float,float,float,float\) r\d+\.xyzw, )(?<coord>\k<uv>\.zwzz), t\d+(?<tail>\.xyzw, s\d+)\n)
[ShaderRegexUV.Pattern.Replace]
${{offset}}resinfo_indexable(texture2d)(float,float,float,float) ${{size}}.xyzw, l(0), t61.xyzw\n
if_nz ${{size}}.x\n${{head}}{coord}, t61${{tail}}\nelse\n${{original}}endif\n
""")
            if case in ("decode_auto", "decode_unbound", "decode_blue"):
                text(mods / "decode.ini", r"""[ShaderRegexDecode]
shader_model = ps_5_0
temps = size
[ShaderRegexDecode.InsertDeclarations]
dcl_resource_texture2d (float,float,float,float) t61
[ShaderRegexDecode.Pattern]
^(?<original>(?<head>sample_indexable\(texture2d\)\(float,float,float,float\) (?<r>r\d+)\.xyz, v\d+\.xyxx, )t\d+(?<tail>\.xywz, s\d+)\n)
(?<decode>mul \k<r>\.x, \k<r>\.x, \k<r>\.z\nmad [^\n]+\ndp2 [^\n]+\nmin [^\n]+\nadd [^\n]+\nsqrt [^\n]+\n)
[ShaderRegexDecode.Pattern.Replace]
resinfo_indexable(texture2d)(float,float,float,float) ${size}.xyzw, l(0), t61.xyzw\n
if_nz ${size}.x\n${head}t61${tail}\nelse\n${original}endif\n${decode}
""")
            pair_shader = next((kind for kind in ("repeat", "dynamic", "scaled") if case.startswith(f"pair_{kind}_")), "pair")
            if case in ("pair_sequence_alias", "pair_sequence_distinct"):
                pair_shader = "pair-distinct"
            elif case == "pair_sequence_same":
                pair_shader = "pair-same"
            elif case in ("pair_sequence_hidden", "pair_sequence_wildcard", "pair_sequence_bounded"):
                pair_shader = "pair-hidden"
            repeated_pair = pair_shader == "repeat"
            if repeated_pair and case != "pair_repeat_ordered":
                if case != "pair_repeat_swap":
                    uv = r"\w+" if case == "pair_repeat_ambiguous" else "zyzz"
                    requires = ""
                    if case in ("pair_repeat_requires", "pair_repeat_missing", "pair_repeat_excludes"):
                        assertion = "!" if case == "pair_repeat_excludes" else "="
                        requires = fr"\A(?{assertion}[\s\S]*^dcl_resource_texture2d[^\n]*\bt62$)[\s\S]*?\K"
                    text(mods / "edit.ini", fr"""[ShaderRegexEdit]
shader_model = ps_5_0
[ShaderRegexEdit.Pattern]
{requires}(?<lookup>^sample_b_indexable\(texture2d\)\(float,float,float,float\) (?<dst>r\d+)\.xyzw, v\d+\.{uv}, t0\.xyzw, s\d+, r\d+\.x\n)
[ShaderRegexEdit.Pattern.Replace]
${{lookup}}mov ${{dst}}.xy, ${{dst}}.yxzw\n
""")
                if case in ("pair_repeat_swap", "pair_repeat_both", "pair_repeat_requires", "pair_repeat_excludes"):
                    name = "bind.ini" if case in ("pair_repeat_requires", "pair_repeat_excludes") else "swap.ini"
                    text(mods / name, r"""[ShaderRegexSwap]
shader_model = ps_5_0
temps = size
[ShaderRegexSwap.InsertDeclarations]
dcl_resource_texture2d (float,float,float,float) t62
[ShaderRegexSwap.Pattern]
(?<original>^(?<head>sample_b_indexable\(texture2d\)\(float,float,float,float\) r\d+\.xyzw, v\d+\.xyxx, )t0(?<tail>\.xyzw, s\d+, r\d+\.x\n))
[ShaderRegexSwap.Pattern.Replace]
resinfo_indexable(texture2d)(float,float,float,float) $size.xyzw, l(0), t62.xyzw\n
if_nz $size.x\n${head}t62${tail}else\n${original}endif\n
""")
            if pair_shader in ("dynamic", "scaled") or case == "pair_repeat_ordered":
                row = 2 if case == "pair_dynamic_wrong_row" else 1
                prefix = fr"^add (?<bias>r\d+\.x), cb0\[0\]\.x, cb0\[{row}\]\.x\n"
                if not repeated_pair and case != "pair_scaled_edit":
                    prefix += r"movc (?<a>r\d+)\.xy, r\d+\.xxxx, (?<v>v\d+)\.zwzz, \k<v>\.xyxx\n"
                if pair_shader == "scaled":
                    lane = "yyyy" if case == "pair_scaled_wrong_lane" else "zzzz"
                    if case == "pair_scaled_edit":
                        prefix += fr"mul (?<a>r\d+)\.xy, v\d+\.xyxx, cb0\[1\]\.{lane}\n"
                    else:
                        prefix += fr"mul (?<b>r\d+)\.xy, \k<v>\.xyxx, cb0\[1\]\.{lane}\n"
            if case in ("pair_dynamic_update", "pair_scaled_edit"):
                slot = 1 if case == "pair_scaled_edit" else 0
                text(mods / "pair.ini", fr"""[ShaderRegexEdit]
shader_model = ps_5_0
[ShaderRegexEdit.Pattern]
(?<body>{prefix}
sample_b_indexable\(texture2d\)\(float,float,float,float\) (?<dst>r\d+)\.xyzw, \k<a>\.xyxx, t{slot}\.xyzw, s\d+, \k<bias>\n)
[ShaderRegexEdit.Pattern.Replace]
${{body}}mov ${{dst}}.y, ${{dst}}.x\n
add ${{dst}}.x, ${{bias}}, -${{bias}}\n
""")
            elif pair_shader in ("dynamic", "scaled") or case == "pair_repeat_ordered":
                bias_arg = "l(0.000000)" if case == "pair_dynamic_changed_bias" else r"${bias}"
                first_uv = r"(?<v>v\d+)\.zyzz" if repeated_pair else r"\k<a>\.xyxx"
                second_uv = r"\k<v>\.xyxx" if repeated_pair else r"\k<b>\.xyxx"
                if case == "pair_dynamic_same":
                    second_uv = first_uv
                elif pair_shader == "dynamic":
                    prefix += r"movc (?<b>r\d+)\.xy, r\d+\.xxxx, \k<v>\.zwzz, \k<v>\.xyxx\n"
                text(mods / "pair.ini", fr"""[ShaderRegexPair]
shader_model = ps_5_0
temps = size
[ShaderRegexPair.InsertDeclarations]
dcl_resource_texture2d (float,float,float,float) t61
dcl_resource_texture2d (float,float,float,float) t62
[ShaderRegexPair.Pattern]
(?<inputs>{prefix})
(?<first>(?<op>sample_b_indexable\(texture2d\)\(float,float,float,float\) )(?<dst>r\d+\.xyzw), (?<uv1>{first_uv}), t0(?<tail>\.xyzw, s\d+, )\k<bias>\n)
(?<second>\k<op>(?<other>r\d+\.xyzw), (?<uv2>{second_uv}), t{0 if repeated_pair else 1}\k<tail>\k<bias>\n)
[ShaderRegexPair.Pattern.Replace]
${{inputs}}resinfo_indexable(texture2d)(float,float,float,float) ${{size}}.xyzw, l(0), t61.xyzw\n
if_nz ${{size}}.x\n${{op}}${{dst}}, ${{uv1}}, t61${{tail}}${{bias}}\nelse\n${{first}}endif\n
resinfo_indexable(texture2d)(float,float,float,float) ${{size}}.xyzw, l(0), t62.xyzw\n
if_nz ${{size}}.x\n${{op}}${{other}}, ${{uv2}}, t62${{tail}}{bias_arg}\nelse\n${{second}}endif\n
""")
            elif case.startswith("pair_sequence"):
                gap = r"(?:mul .+\n)?"
                if case in ("pair_sequence_gap", "pair_sequence_reordered"):
                    gap = r"(?<weight>mul .+\n)(?<offset>add .+\n)"
                elif case == "pair_sequence_wildcard":
                    gap = r"(?:.*\n)*?"
                elif case == "pair_sequence_bounded":
                    gap = r"(?:.*\n){0,1}"
                setup = ""
                method = "sample_indexable"
                argument = ""
                if pair_shader in ("pair-same", "pair-distinct"):
                    method = "sample_b_indexable"
                    setup = r"add (?<firstSum>r\d+\.x), cb0\[0\]\.x, cb0\[1\]\.x\n"
                    argument = r", \k<firstSum>"
                second = r"\k<tail>"
                if case == "pair_sequence_distinct":
                    setup += r"add (?<secondSum>r\d+\.x), cb0\[0\]\.x, cb0\[2\]\.x\n"
                    second = r"\k<sampler>, \k<secondSum>"
                between = {"pair_sequence_removed": "", "pair_sequence_duplicate": "${between}${between}",
                           "pair_sequence_reordered": "${offset}${weight}"}.get(case, "${between}")
                gate = "x" if case == "pair_sequence_wrong_gate" else "y"
                uv = "v1.yxxx" if case == "pair_sequence_invalid" else "${uv}"
                text(mods / "pair.ini", fr"""[ShaderRegexPair]
shader_model = ps_5_0
temps = size gates enabled active tint
[ShaderRegexPair.InsertDeclarations]
dcl_resource_texture1d (float,float,float,float) t120
dcl_resource_texture2d (float,float,float,float) t61
dcl_resource_texture2d (float,float,float,float) t62
[ShaderRegexPair.Pattern]
(?<head>dcl_temps \d+\n{setup})
(?<first>(?<op>{method}\(texture2d\)\(float,float,float,float\) )(?<dst>r\d+\.xyzw), (?<uv>v\d+\.xyxx), t0(?<tail>(?<sampler>\.xyzw, s\d+){argument})\n)
(?<between>{gap})(?<second>\k<op>(?<other>r\d+\.xyzw), \k<uv>, t1(?<otherTail>{second})\n)
(?<out>mov o0\.xyzw, r\d+\.xyzw\n)
[ShaderRegexPair.Pattern.Replace]
${{head}}ld_indexable(texture1d)(float,float,float,float) ${{enabled}}.xyzw, l(169, 0), t120.xyzw\n
resinfo_indexable(texture2d)(float,float,float,float) ${{size}}.xyyy, l(0), t61.xyzw\n
add ${{gates}}.x, ${{size}}.x, ${{size}}.y\n
resinfo_indexable(texture2d)(float,float,float,float) ${{size}}.xyyy, l(0), t62.xyzw\n
add ${{gates}}.y, ${{size}}.x, ${{size}}.y\n
if_nz ${{gates}}.x\n${{op}}${{dst}}, ${{uv}}, t61${{tail}}\nelse\n${{first}}endif\n
{between}if_nz ${{enabled}}.x\nif_nz ${{gates}}.{gate}\n${{op}}${{other}}, {uv}, t62${{otherTail}}\nelse\n${{second}}endif\nelse\n${{second}}endif\n
mov ${{active}}.x, l(0)\n
if_nz ${{enabled}}.y\n
resinfo_indexable(texture2d)(float,float,float,float) ${{size}}.xyzw, l(0), t61.xyzw\n
if_nz ${{size}}.x\n
mov ${{size}}.xy, l(0,0)\nld_indexable(texture2d)(float,float,float,float) ${{tint}}.xyzw, ${{size}}.xy, t61.xyzw\n
lt ${{active}}.x, ${{tint}}.w, l(1.0)\ndiscard_nz ${{active}}.x\n
mov ${{active}}.x, l(1)\n
endif\nendif\n
if_nz ${{active}}.x\nmov o0.xyzw, ${{tint}}.xyzw\nelse\n${{out}}endif\n
""")
            elif case in ("pair_auto", "pair_unbound", "pair_invalid_second"):
                uv = "v1.yxxx" if case == "pair_invalid_second" else "${uv}"
                text(mods / "pair.ini", fr"""[ShaderRegexPair]
shader_model = ps_5_0
temps = size
[ShaderRegexPair.InsertDeclarations]
dcl_resource_texture2d (float,float,float,float) t61
dcl_resource_texture2d (float,float,float,float) t62
[ShaderRegexPair.Pattern]
^(?<first>(?<op>sample_indexable\(texture2d\)\(float,float,float,float\) )(?<dst>r\d+\.xyzw), (?<uv>v\d+\.xyxx), t\d+(?<tail>\.xyzw, s\d+)\n)
(?<second>\k<op>(?<other>r\d+\.xyzw), \k<uv>, t\d+\k<tail>\n)
[ShaderRegexPair.Pattern.Replace]
resinfo_indexable(texture2d)(float,float,float,float) ${{size}}.xyzw, l(0), t61.xyzw\n
if_nz ${{size}}.x\n${{op}}${{dst}}, ${{uv}}, t61${{tail}}\nelse\n${{first}}endif\n
resinfo_indexable(texture2d)(float,float,float,float) ${{size}}.xyzw, l(0), t62.xyzw\n
if_nz ${{size}}.x\n${{op}}${{other}}, {uv}, t62${{tail}}\nelse\n${{second}}endif\n
""")
            dependent = case.startswith("modulated_chain_")
            reverse = case.startswith("modulated_chain_reverse")
            chain_callback = case == "modulated_chain_callback" or reverse
            alias = case.startswith("modulated_alias")
            if alias or case == "modulated_update_alias":
                slot = 63 if case == "modulated_alias_direct" else 61
                lane = "z" if case == "modulated_alias_lane" else "x"
                text(mods / "layout.ini", f"""namespace = Sample
[TextureLayoutFabric]
alias.fabric = t{slot}.{lane}
match = ps->srv_sampled(0) >= 0
ps-t[ps->srv_sampled(0)] = fabric

[MaterialFabric]
layout = TextureLayoutFabric
fabric = ResourceGreen
""")
            if dependent or (alias and case != "modulated_alias_direct"):
                coord = "v1.yxxx" if case == "modulated_chain_invalid" else "${uv}"
                callback = case.startswith("modulated_alias_callback")
                callbacks = """filter_index = 42
pre run = CommandListChoose
post run = CommandListRestore
[Constants]
global $available = 1
global $restored = 0
[CommandListChoose]
if $available == 1 && ps == 42
    ps-t62 = ResourceBlue
else
    ps-t62 = ResourceRed
endif
$available = 0
[CommandListRestore]
ps-t62 = null
$available = 1
$restored = 1
""" if callback else ""
                namespace = "namespace = Sample" if callback else ""
                if chain_callback:
                    namespace = "namespace = Overlay"
                    callbacks = "pre ps-t62 = Resource\\Sample\\Blue\npost ps-t62 = null\n"
                text(mods / "wrap.ini", fr"""{namespace}
[ShaderRegexWrap]
shader_model = ps_5_0
temps = size
{callbacks}[ShaderRegexWrap.InsertDeclarations]
dcl_resource_texture2d (float,float,float,float) t62
[ShaderRegexWrap.Pattern]
\A(?=[\s\S]*^dcl_resource_texture2d[^\n]*\bt61$)(?![\s\S]*^dcl_resource_\w+[^\n]*\bt62$)[\s\S]*?\K
(?<original>^if_nz r\d+\.x\n(?<head>sample\w+\(texture2d\)\(float,float,float,float\) r\d+\.xyzw, )(?<uv>v\d+\.xyxx), t61(?<tail>\.xyzw,[^\n]+)\nelse\nsample[^\n]+\nendif\n)
[ShaderRegexWrap.Pattern.Replace]
resinfo_indexable(texture2d)(float,float,float,float) ${{size}}.xyzw, l(0), t62.xyzw\n
if_nz ${{size}}.x\n${{head}}{coord}, t62${{tail}}\nelse\n${{original}}endif\n
""")
            if case == "modulated_chain_reverse_three":
                text(mods / "finish.ini", r"""namespace = Finish
[ShaderRegexFinish]
shader_model = ps_5_0
temps = size
[ShaderRegexFinish.InsertDeclarations]
dcl_resource_texture2d (float,float,float,float) t63
[ShaderRegexFinish.Pattern]
(?<original>^if_nz r\d+\.x\n(?<head>sample\w+\(texture2d\)\(float,float,float,float\) r\d+\.xyzw, v\d+\.xyxx, )t62(?<tail>\.xyzw,[^\n]+)\nelse\nif_nz [^\n]+\nsample[^\n]+\nelse\nsample[^\n]+\nendif\nendif\n)
[ShaderRegexFinish.Pattern.Replace]
resinfo_indexable(texture2d)(float,float,float,float) $size.xyzw, l(0), t63.xyzw\n
if_nz $size.x\n${head}t63${tail}\nelse\n${original}endif\n
""")
            if case == "direct_update_gradient":
                text(mods / "update.ini", r"""[ShaderRegexTint]
shader_model = ps_5_0
temps = tint
[ShaderRegexTint.InsertDeclarations]
dcl_resource_texture2d (float,float,float,float) t61
[ShaderRegexTint.Pattern]
(?<lookup>^sample_indexable\(texture2d\)\(float,float,float,float\) (?<dst>r\d+)\.xyzw, (?<uv>v\d+\.xyxx), t0\.xyzw, (?<sampler>s\d+)\n)
[ShaderRegexTint.Pattern.Replace]
${lookup}sample_indexable(texture2d)(float,float,float,float) $tint.xyzw, ${uv}, t61.xyzw, ${sampler}\n
mul ${dst}.xyzw, ${dst}.xxxx, $tint.xyzw\n
""")
            if case.startswith("pair_blend"):
                dest = "r2" if case == "pair_blend_fixed" else r"r\d+"
                factor = "5" if case == "pair_blend_wrong_weight" else "25"
                edit = r"mov ${dst}.xy, ${dst}.yxzw\n"
                if case == "pair_blend_sources":
                    edit = r"mov ${dst}.xz, ${second}.xxyw\nmov ${dst}.y, ${first}.xxxx\n"
                text(mods / "blend.ini", fr"""[ShaderRegexBlend]
shader_model = ps_5_0
[ShaderRegexBlend.Pattern]
(?<blend>^(?<op>sample_indexable\(texture2d\)\(float,float,float,float\) )(?<first>r\d+)\.xyzw, (?<uv>v\d+\.xyxx), t0(?<tail>\.xyzw, s\d+\n)
\k<op>(?<second>r\d+)\.xyzw, \k<uv>, t1\k<tail>
mul (?<dst>{dest})\.xyzw, \k<first>\.xyzw, l\(0\.{factor}0*\)\n
mad \k<dst>\.xyzw, \k<second>\.xyzw, l\(0\.750*\), \k<dst>\.xyzw\n)
[ShaderRegexBlend.Pattern.Replace]
${{blend}}{edit}
""")
            consecutive = case in ("modulated_update_order", "modulated_update_exclusive", "modulated_update_conflict")
            if consecutive or case == "modulated_update_alias":
                condition = "(?!ld_indexable)" if case == "modulated_update_exclusive" else ""
                swizzle = "xzyw" if case == "modulated_update_alias" else "yxzw"
                declaration = scale = ""
                if case == "modulated_update_conflict":
                    declaration = """temps = coord
[ShaderRegexSwizzle.InsertDeclarations]
dcl_resource_texture2d (float,float,float,float) t61
"""
                    scale = (r"ftou $coord.xy, l(0.0, 0.0, 0.0, 0.0)\n"
                             r"ld_indexable(texture2d)(float,float,float,float) $coord.xyzw, $coord.xy, t61.xyzw\n"
                             r"mul ${dst}.xyz, ${dst}.xyzw, $coord.yyyy\n")
                    text(mods / "zzz_conflict.ini", r"""[ShaderRegexConflict]
shader_model = ps_5_0
temps = value
[ShaderRegexConflict.InsertDeclarations]
dcl_resource_buffer (float,float,float,float) t61
[ShaderRegexConflict.Pattern]
(?<lookup>^sample_indexable\(texture2d\)\(float,float,float,float\) (?<dst>r\d+)\.xyzw, v\d+\.xyxx, t0\.xyzw, s0\n)
[ShaderRegexConflict.Pattern.Replace]
${lookup}ld_indexable(buffer)(float,float,float,float) $value.xyzw, l(0), t61.xyzw\n
mov ${dst}.xyz, $value.xyzw\n
""")
                text(mods / "zz_swizzle.ini", fr"""[ShaderRegexSwizzle]
shader_model = ps_5_0
{declaration}[ShaderRegexSwizzle.Pattern]
(?<lookup>^sample_indexable\(texture2d\)\(float,float,float,float\) (?<dst>r\d+)\.xyzw, v\d+\.xyxx, t0\.xyzw, s0\n){condition}
[ShaderRegexSwizzle.Pattern.Replace]
${{lookup}}mov ${{dst}}.xyz, ${{dst}}.{swizzle}\n{scale}
""")
            if case.startswith(("modulated_update", "pair_update")) and case != "modulated_update_alias":
                if case == "pair_update_order":
                    # Only the second lookup still matches ShaderRegexEdit after this DXBC rule.
                    text(mods / "before.ini", r"""[ShaderRegexBefore]
shader_model = ps_5_0
[ShaderRegexBefore.Pattern]
(?<start>^sample_indexable.*?,) v0\.xyxx, t0\.xyzw
[ShaderRegexBefore.Pattern.Replace]
${start}  v0.xyxx, t0.xyzw
""")
                destination = "r0" if case == "modulated_update_fixed" else r"r\d+"
                source = r"t\d+" if observed or case == "pair_update_ambiguous" else "t0"
                operation = (r"mov ${dst}.xyz, ${dst}.zxyw\n" if consecutive
                             else r"add ${dst}.y, ${dst}.x, ${dst}.y\nmov ${dst}.x, l(0.000000)\n")
                text(mods / "update.ini", fr"""[ShaderRegexEdit]
shader_model = ps_5_0
temps = flag
[ShaderRegexEdit.InsertDeclarations]
dcl_resource_texture1d (float,float,float,float) t120
[ShaderRegexEdit.Pattern]
(?<lookup>^sample_indexable\(texture2d\)\(float,float,float,float\) (?<dst>{destination})\.xyzw, v\d+\.xyxx, {source}\.xyzw, s0\n)
[ShaderRegexEdit.Pattern.Replace]
${{lookup}}ld_indexable(texture1d)(float,float,float,float) $flag.x, l(169,0), t120.x\n
if_nz $flag.x\n
{operation}endif\n
""")
            infer_sample = case in ("modulated_auto", "modulated_alias_direct", "modulated_wrong_input", "modulated_fixed_temp", "pair_swap_observed", "pair_swap_mismatch") or (
                dependent and case != "modulated_chain_mapped")
            if infer_sample or case in ("modulated_chain_mapped", "modulated_override", "modulated_unbound", "modulated_changed_uv",
                                        "bias_override_level", "bias_override_ambiguous"):
                if not infer_sample:
                    method = {"bias_override_level": "_l", "bias_override_ambiguous": "_b"}.get(case, "")
                    extra = ", l(0.000000)" if method else ""
                    mapping = (f"sample{method}_indexable(texture2d)(float,float,float,float) "
                               f"r3.xyzw, v1.xyxx, t0.xyzw, s0{extra}")
                    backend = fr"""dx12_match_render_targets = >=1
dx12_projection = {mapping}
[ShaderRegexSource.DxilPattern]
define void @ps\(\)
""" if api == "dxil" else f"""spirv_projection = {mapping}
[ShaderRegexSource.SpirvPattern]
^@zz_entry$
"""
                    text(mods / "Mapping" / "inputs.ini", f"""[ShaderRegexSource]
shader_model = ps_5_0
{backend}""")
                destination = "r0" if case == "modulated_fixed_temp" else r"r\d+"
                source = "v2" if case in ("modulated_wrong_input", "modulated_chain_missing") else r"v\d+"
                texture = r"t\d+" if observed else "t0"
                uv = "v1.yxxx" if case == "modulated_changed_uv" else "${uv}"
                text(mods / "surface.ini", fr"""{'namespace = Weave' if reverse else ''}
[ShaderRegexSwap]
shader_model = ps_5_0
temps = size
[ShaderRegexSwap.InsertDeclarations]
dcl_resource_texture2d (float,float,float,float) t61
[ShaderRegexSwap.Pattern]
(?<original>^(?<head>sample\w+\(texture2d\)\(float,float,float,float\)\h+{destination}\.xyzw,\h*)(?<uv>{source}\.xyxx),\h*{texture}(?<tail>\.xyzw,[^\n]+)\n)
[ShaderRegexSwap.Pattern.Replace]
resinfo_indexable(texture2d)(float,float,float,float) ${{size}}.xyzw, l(0), t61.xyzw\n
if_nz ${{size}}.x\n
${{head}}{uv}, t61${{tail}}\n
else\n
${{original}}endif\n
""")
            flow = case.startswith("direct_flow_")
            projected_raw = case in ("direct_projected_write", "direct_projected_read")
            sample_mapping = flow or case in ("direct_inferred_gradient", "modulated_inferred_gradient", "bias_inferred")
            if projected_raw or sample_mapping:
                target = "r7" if case == "direct_projected_read" else "r4"
                mapping = fr"mov {target}.xyzw, r8.xyzw\nmov r5.xy, r9.xyxx"
                backend = fr"""dx12_match_render_targets = >=1
dx12_projection = {mapping}
[ShaderRegexSource.DxilPattern]
define void @ps\(\)
""" if api == "dxil" else f"""spirv_projection = {mapping}
[ShaderRegexSource.SpirvPattern]
^@zz_entry$
"""
                text(mods / "Mapping" / "inputs.ini", f"""[ShaderRegexSource]
shader_model = ps_5_0
projection_sample = r8
projection_uv = r9
{backend}""")
            if projected_raw:
                text(mods / "surface.ini", r"""namespace = Raw
[ResourceWords]
type = RWBuffer
format = R32_FLOAT
data = 1 0 0 1

[ShaderRegexStore]
shader_model = ps_5_0
temps = flag color
[ShaderRegexStore.InsertDeclarations]
dcl_uav_raw u5
dcl_resource_texture1d (float,float,float,float) t120
[ShaderRegexStore.Pattern]
(?<inputs>mov (?:(?<write>r4)|r7)\.xyzw, r8\.xyzw\nmov r5\.xy, r9\.xyxx\n)ret\n
[ShaderRegexStore.Pattern.Replace]
${inputs}${write:+
ld_indexable(texture1d)(float,float,float,float) $flag.x, l(163,0), t120.z\n
if_nz $flag.x\n
mov $color.xyzw, ${write}.xyzw\n
mov ${write}.xy, $color.yxzw\n
store_raw u5.xyzw, l(0), ${write}.xyzw\n
else\n
ld_raw $color.xyzw, l(0), u5.xyzw\n
endif\n
:
ld_raw $color.xyzw, l(0), u5.yxzw\n
}
mov o0.xyzw, $color.xyzw\nret\n
""")
            elif sample_mapping:
                adjustment = ""
                if case == "direct_flow_raw":
                    text(mods / "adjust.ini", r"""namespace = Adjust
[ResourceWords]
type = RWBuffer
format = R32_FLOAT
data = 0 0 0.25 0

[ResourceBias]
type = Buffer
format = R32_FLOAT
data = 0.5

[ShaderRegexAdjust]
shader_model = ps_5_0
temps = value
[ShaderRegexAdjust.InsertDeclarations]
dcl_uav_raw u6
dcl_resource_buffer (float,float,float,float) t127
[ShaderRegexAdjust.Pattern]
(?<inputs>mov (?<sample>r\d+)\.xyzw, r\d+\.xyzw\nmov r\d+\.xy, r\d+\.xyxx\n)ret\n
[ShaderRegexAdjust.Pattern.Replace]
${inputs}ld_raw ${sample}.w, l(0), u6.xyzz\n
ld_indexable(buffer)(float,float,float,float) $value.xyzw, l(0), t127.xyzw\n
add ${sample}.w, ${sample}.w, $value.x\nret\n
""")
                    adjustment = r"ld_raw [^\n]+\nld_indexable[^\n]+\nadd [^\n]+\n"
                elif case.startswith("direct_flow_type_"):
                    text(mods / "adjust.ini", r"""[ShaderRegexAdjust]
shader_model = ps_5_0
[ShaderRegexAdjust.InsertDeclarations]
dcl_resource_texture2d (float,float,float,float) t62
[ShaderRegexAdjust.Pattern]
(?<inputs>mov (?<sample>r\d+)\.xyzw, r\d+\.xyzw\nmov r\d+\.xy, r\d+\.xyxx\n)ret\n
[ShaderRegexAdjust.Pattern.Replace]
${inputs}resinfo_indexable(texture2d)(float,float,float,float)_uint ${sample}.xy, l(0), t62.xyzw\n
ult ${sample}.w, l(0), ${sample}.x\n
mov ${sample}.z, ${sample}.w\nret\n
""")
                    adjustment = r"resinfo_indexable[^\n]+\nult [^\n]+\nmov r\d+\.z, r\d+\.w\n"
                    if case in ("direct_flow_type_bound", "direct_flow_type_empty"):
                        text(mods / "copy.ini", r"""[ShaderRegexCopy]
shader_model = ps_5_0
[ShaderRegexCopy.Pattern]
(?<tail>mov (?<sample>r\d+)\.z, r\d+\.w\n)ret\n
[ShaderRegexCopy.Pattern.Replace]
${tail}if_nz ${sample}.z\n
mov ${sample}.y, l(0.25)\n
else\niadd ${sample}.y, l(0x3effffff), l(1)\n
iadd ${sample}.y, l(0x7e000000), -${sample}.y\nendif\nret\n
""")
                        adjustment += r"if_nz [^\n]+\nmov [^\n]+\nelse\niadd [^\n]+\niadd [^\n]+\nendif\n"
                elif case.startswith("direct_flow_branch_"):
                    text(mods / "adjust.ini", r"""[ShaderRegexAdjust]
shader_model = ps_5_0
temps = dims color
filter_index = 42
pre run = CommandListBind
[CommandListBind]
if ps == 42
    ps-t62 = Resource\Sample\Green
endif
[ShaderRegexAdjust.InsertDeclarations]
dcl_resource_texture2d (float,float,float,float) t62
dcl_resource_texture2d (float,float,float,float) t63
[ShaderRegexAdjust.Pattern]
(?<inputs>mov (?<sample>r\d+)\.xyzw, r\d+\.xyzw\nmov (?<uv>r\d+)\.xy, r\d+\.xyxx\n)ret\n
[ShaderRegexAdjust.Pattern.Replace]
${inputs}resinfo_indexable(texture2d)(float,float,float,float)_uint $dims.xy, l(0), t63.xyzw\n
if_nz $dims.x\n
sample_l_indexable(texture2d)(float,float,float,float) $color.xyzw, ${uv}.xyxx, t62.xyzw, s0, l(0.0)\n
if_z $color.x\n
mul ${sample}.w, $color.y, l(0.25)\n
endif\n
else\n
mul ${sample}.w, ${sample}.w, l(0.5)\n
endif\nret\n
""")
                    adjustment = r"resinfo_indexable[^\n]+\nif_nz [^\n]+\n(?:[^\n]+\n)*?endif\n"
                    if case == "direct_flow_branch_rollback":
                        text(mods / "broken.ini", r"""[ShaderRegexBroken]
shader_model = ps_5_0
[ShaderRegexBroken.Pattern]
(?<tail>mul (?<sample>r\d+)\.w, r\d+\.w, l\(0\.5\)\nendif\n)ret\n
[ShaderRegexBroken.Pattern.Replace]
${tail}if_nz ${sample}.x\nmov ${sample}.w, l(0.0)\nret\n
""")
                elif case in ("direct_flow_resources", "direct_flow_inherit", "direct_flow_unused", "direct_flow_shadow"):
                    sampler = 0 if case == "direct_flow_inherit" else 14
                    declaration = f"dcl_sampler s{sampler}, mode_default" if sampler else ""
                    shadow = ""
                    if case == "direct_flow_shadow":
                        declaration += "\ndcl_resource_texture2d (float,float,float,float) t0\ndcl_sampler s0, mode_default"
                        shadow = r"sample_indexable(texture2d)(float,float,float,float) $color.xyzw, ${uv}.xyxx, t0.xyzw, s0\n"
                    text(mods / "adjust.ini", fr"""[ShaderRegexAdjust]
shader_model = ps_5_0
temps = color gain
filter_index = 42
pre run = CommandListBind
[CommandListBind]
if ps == 42
    ps-t62 = Resource\Sample\Green
    x37 = 0.25
endif
[ShaderRegexAdjust.InsertDeclarations]
dcl_resource_texture1d (float,float,float,float) t120
dcl_resource_texture2d (float,float,float,float) t62
{declaration}
[ShaderRegexAdjust.Pattern]
(?<inputs>mov (?<sample>r\d+)\.xyzw, r\d+\.xyzw\nmov (?<uv>r\d+)\.xy, r\d+\.xyxx\n)ret\n
[ShaderRegexAdjust.Pattern.Replace]
${{inputs}}{shadow}sample_l_indexable(texture2d)(float,float,float,float) $color.xyzw, ${{uv}}.xyxx, t62.xyzw, s{sampler}, l(0.0)\n
ld_indexable(texture1d)(float,float,float,float) $gain.xyzw, l(37,0), t120.xyzw\n
mul ${{sample}}.w, $color.y, $gain.x\nret\n
""")
                    adjustment = r"(?:sample_indexable[^\n]+\n)?sample_l_indexable[^\n]+\nld_indexable[^\n]+\nmul r\d+\.w, [^\n]+\n"
                elif flow:
                    invalid = r"mul ${uv}.w, ${sample}.w, l(0.25)\n" if case == "direct_flow_invalid" else ""
                    resource = "Green" if case == "direct_flow_live" else "Red"
                    text(mods / "adjust.ini", fr"""[ShaderRegexAdjust]
shader_model = ps_5_0
filter_index = 42
pre run = CommandListBind
[CommandListBind]
if ps == 42
    ps-t61 = Resource\Sample\{resource}
endif
[ShaderRegexAdjust.Pattern]
(?<inputs>mov (?<sample>r\d+)\.xyzw, r\d+\.xyzw\nmov (?<uv>r\d+)\.xy, r\d+\.xyxx\n)ret\n
[ShaderRegexAdjust.Pattern.Replace]
${{inputs}}mul ${{sample}}.w, ${{sample}}.w, l(0.25)\n{invalid}ret\n
""")
                if case in ("direct_flow_live", "direct_flow_dead"):
                    adjustment = r"mul r\d+\.w, r\d+\.w, l\(0\.25\)\n"
                if case == "direct_flow_invalid":
                    adjustment = r"(?:mul r\d+\.w, r\d+\.w, l\(0\.25\)\n)*"
                if case == "direct_flow_live":
                    text(mods / "copy.ini", r"""[ShaderRegexCopy]
shader_model = ps_5_0
[ShaderRegexCopy.Pattern]
(?<scale>mul (?<sample>r\d+)\.w, r\d+\.w, l\(0\.25\)\n)ret\n
[ShaderRegexCopy.Pattern.Replace]
${scale}mov ${sample}.z, ${sample}.w\nret\n
""")
                    adjustment += r"mov r\d+\.z, r\d+\.w\n"
                condition = {
                    "direct_flow_live": r"eq $test.x, ${sample}.z, l(0.25)",
                    "direct_flow_dead": r"eq $test.x, ${sample}.x, l(1.0)",
                    "direct_flow_unused": r"eq $test.x, ${sample}.x, l(1.0)",
                    "direct_flow_resources": r"eq $test.x, ${sample}.w, l(0.25)",
                    "direct_flow_inherit": r"eq $test.x, ${sample}.w, l(0.25)",
                    "direct_flow_shadow": r"eq $test.x, ${sample}.w, l(0.25)",
                    "direct_flow_branch_bound": r"eq $test.x, ${sample}.w, l(0.25)",
                    "direct_flow_branch_rollback": r"eq $test.x, ${sample}.w, l(0.25)",
                    "direct_flow_branch_missing": r"eq $test.x, ${sample}.w, l(0.5)",
                    "direct_flow_branch_dead": r"eq $test.x, ${sample}.x, l(1.0)",
                    "direct_flow_type_uint": r"utof $test.y, ${sample}.x\nge $test.x, $test.y, l(1.0)",
                    "direct_flow_type_mask": r"ieq $test.x, ${sample}.z, l(0xffffffff)",
                    "direct_flow_type_bound": r"ieq $test.x, ${sample}.y, l(0x3e800000)",
                    "direct_flow_type_empty": r"eq $test.x, ${sample}.y, l(0.5)",
                    "direct_flow_raw": r"ieq $test.x, ${sample}.w, l(0x3f400000)",
                }.get(case, r"ge $test.x, ${sample}.w, l(0.750000)")
                text(mods / "surface.ini", fr"""[ShaderRegexOverlay]
shader_model = ps_5_0
temps = color test
[ShaderRegexOverlay.InsertDeclarations]
dcl_resource_texture2d (float,float,float,float) t61
[ShaderRegexOverlay.Pattern]
(?<inputs>mov (?<sample>r\d+)\.xyzw, r\d+\.xyzw\nmov (?<uv>r\d+)\.xy, r\d+\.xyxx\n{adjustment})ret\n
[ShaderRegexOverlay.Pattern.Replace]
${{inputs}}sample_indexable(texture2d)(float,float,float,float) $color.xyzw, ${{uv}}.xyxx, t61.xyzw, s0\n
{condition}\n
movc o0.xyzw, $test.xxxx, $color.xyzw, o0.xyzw\n
ret\n
""")
            if case in ("inferred_normal", "ambiguous_normal"):
                (mods / "Mapping").mkdir()
                backend = r"""dx12_match_render_targets = >=2
dx12_projection = mov r4.xyz, r8.xyzx
[ShaderRegexNormal.DxilPattern]
define void @ps\(\)
""" if api == "dxil" else r"""spirv_projection = mov r4.xyz, r8.xyzx
[ShaderRegexNormal.SpirvPattern]
^@zz_entry$
"""
                text(mods / "Mapping" / "normal.ini", f"""[ShaderRegexNormal]
shader_model = ps_5_0
projection_normal = r8
{backend}""")
                text(mods / "surface.ini", r"""[ShaderRegexSurface]
shader_model = ps_5_0
temps = color test
filter_index = 42
pre run = CommandListBind
[CommandListBind]
if ps == 42
    ps-t61 = Resource\Sample\Green
endif
[ShaderRegexSurface.InsertDeclarations]
dcl_resource_texture2d (float,float,float,float) t61
[ShaderRegexSurface.Pattern]
(?<normal>mov (?<reg>r\d+)\.xyz, r\d+\.xyzx\n)ret\n
[ShaderRegexSurface.Pattern.Replace]
${normal}sample_l_indexable(texture2d)(float,float,float,float) $color.xyzw, v1.xyxx, t61.xyzw, s0, l(0.000000)\n
ge $test.x, ${reg}.z, l(0.500000)\n
movc o0.xyzw, $test.xxxx, $color.xyzw, o0.xyzw\n
ret\n
""")
            if case in ("projected", "projected_missing"):
                (mods / "Mapping").mkdir()
                text(mods / "Mapping" / "inputs.ini", r"""[ShaderRegexInputs]
shader_model = ps_5_0
temps = dxbc_r1_x dxbc_cb0_1_x dxbc_s0 zero
spirv_projection = dp3 r0.x, r1.xxxx, r1.xxxx\nrsq r0.x, r0.x\nmul r2.x, r0.x, cb0[1].x
[ShaderRegexInputs.InsertDeclarations]
dcl_sampler s14, mode_default
[ShaderRegexInputs.SpirvPatternA]
^@zz_globals$
[ShaderRegexInputs.SpirvPatternA.Replace]
${zero} = OpConstantNull %zz_v4float\n
${dxbc_r1_x} = OpConstant %zz_float 0.577350269\n
@zz_globals
[ShaderRegexInputs.SpirvPatternB]
^OpStore %zz_out_loc0 (?<base>%\w+)$
[ShaderRegexInputs.SpirvPatternB.Replace]
${dxbc_cb0_1_x} = OpCompositeExtract %zz_float ${base} 3\n
${dxbc_s0} = OpLoad %zz_sampler %s14\n
OpStore %zz_out_loc0 ${zero}
""")
                register = "${scale}" if case == "projected" else "r3"
                text(mods / "surface.ini", fr"""[ShaderRegexSurface]
shader_model = ps_5_0
temps = color
[ShaderRegexSurface.InsertDeclarations]
dcl_resource_texture2d (float,float,float,float) t61
[ShaderRegexSurface.Pattern]
(?<normal>dp3 r0\.x, r1\.xxxx, r1\.xxxx\nrsq r0\.x, r0\.x\nmul (?<scale>r\d+)\.x, r0\.x, cb0\[1\]\.x\n)ret\n
[ShaderRegexSurface.Pattern.Replace]
${{normal}}sample_l_indexable(texture2d)(float,float,float,float) $color.xyzw, v1.xyxx, t61.xyzw, s0, l(0.000000)\n
mul o0.xyzw, $color.xyzw, {register}.xxxx\n
ret\n
""")
            if capture_outputs:
                source = "second" if case == "outputs_wrong_source" else "first"
                replacement = "l(1.0, 0.0, 0.0, 1.0)" if packed else "$glow.xyzx"
                row = 5 if case == "outputs_out_of_range" else 4
                text(mods / "outputs.ini", fr"""[ShaderRegexOutputs]
shader_model = ps_5_0
temps = base glow test
[ShaderRegexOutputs.Pattern]
(?<math>^dp3 .*\nrsq .*\nmul (?<n>r\d+)\.xyz, .*\n)mov o0\.xyz, (?<first>r\d+\.xyzx)\nmov o1\.xyz, (?<second>r\d+\.xyzx)\n(?<end>ret\n)
[ShaderRegexOutputs.Pattern.Replace]
${{math}}mov $base.xyz, ${{{source}}}\nmov $glow.xyz, ${{second}}\n
mad $test.x, ${{n}}.z, cb0[{row}].x, cb0[2].x\n
ge $test.x, $test.x, l(0.75)\n
movc o0.xyz, $test.xxxx, {replacement}, $base.xyzx\n
mov o1.xyz, $base.xyzx\n${{end}}
""")
            elif case.startswith("outputs_"):
                text(mods / "outputs.ini", r"""[ShaderRegexOutputs]
shader_model = ps_5_0
[ShaderRegexOutputs.Pattern]
(?<end>^ret\n?)
[ShaderRegexOutputs.Pattern.Replace]
mov o0.xyzw, o1.yxzw\n
mov o1.xyzw, o0.xyzw\n${end}
""")
            if case.startswith("ir_chain_"):
                gate = {
                    "ir_chain_kill": r"lt $test.x, o0.w, l(0.5)\ndiscard_nz $test.x\n",
                    "ir_chain_keep": r"ge $test.x, o0.w, l(0.5)\ndiscard_nz $test.x\n",
                    "ir_chain_invalid": r"add o0.w, o0.w, v31.x\n",
                }[case]
                text(mods / "chain.ini", fr"""[ShaderRegexA]
shader_model = ps_5_0
temps = coord value
[ShaderRegexA.InsertDeclarations]
dcl_resource_texture2d (float,float,float,float) t61
[ShaderRegexA.Pattern]
(?<end>^ret\n?)
[ShaderRegexA.Pattern.Replace]
ftou $coord.xy, l(0.0, 0.0, 0.0, 0.0)\n
ld_indexable(texture2d)(float,float,float,float) $value.xyzw, $coord.xy, t61.xyzw\n
mul o0.w, $value.y, l(0.25)\n${{end}}
[ShaderRegexB]
shader_model = ps_5_0
temps = test
[ShaderRegexB.Pattern]
(?<end>^ret\n?)
[ShaderRegexB.Pattern.Replace]
{gate}${{end}}
[ShaderRegexC]
shader_model = ps_5_0
temps = test
[ShaderRegexC.Pattern]
(?<end>^ret\n?)
[ShaderRegexC.Pattern.Replace]
eq $test.x, o0.w, l(0.25)\n
movc o0.xyzw, $test.xxxx, l(0.0, 1.0, 0.0, 1.0), o0.xyzw\n${{end}}
""")
            if case in ("translated_cube", "translated_cube_mismatch", "translated_array"):
                cube = case != "translated_array"
                dimension = "texturecube" if cube else "texture2darray"
                opcode = "sample_l" if cube else "sample"
                lod = ", l(0.0)" if cube else ""
                text(mods / "translate.ini", fr"""[ShaderRegexLayer]
shader_model = ps_5_0
[ShaderRegexLayer.InsertDeclarations]
dcl_resource_{dimension} (float,float,float,float) t61
dcl_sampler s14, mode_default
[ShaderRegexLayer.Pattern]
(?<done>^\h*ret\n?)
[ShaderRegexLayer.Pattern.Replace]
{opcode}_indexable({dimension})(float,float,float,float) o0.xyzw, l(0.0, 0.0, 1.0, 0.0), t61.xyzw, s14{lod}\n
${{done}}
""")
            if case == "translated_dead":
                text(mods / "translate.ini", r"""[ShaderRegexDead]
shader_model = ps_5_0
temps = tex
[ShaderRegexDead.InsertDeclarations]
dcl_resource_texture2d (float,float,float,float) t0
dcl_sampler s0, mode_default
dcl_uav_raw u4
[ShaderRegexDead.Pattern]
(?<done>^\h*ret\n?)
[ShaderRegexDead.Pattern.Replace]
sample_indexable(texture2d)(float,float,float,float) $tex.xyzw, v1.xyxx, t0.xyzw, s0\n
mov o0.xyzw, l(0.0, 1.0, 0.0, 1.0)\n
${done}
""")
            if case in ("translated_offset", "translated_offset_rg", "translated_kill"):
                text(mods / "translate.ini", r"""[ShaderRegexOffset]
shader_model = ps_5_0
temps = pos tex
[ShaderRegexOffset.InsertDeclarations]
dcl_resource_texture2d (float,float,float,float) t61
[ShaderRegexOffset.PatternEnd]
(?<done>^\h*ret\n?)
[ShaderRegexOffset.PatternEnd.Replace]
ftoi $pos.xy, l(-1.000000, -1.000000, 0.000000, 0.000000)\n
ld_aoffimmi_indexable(1,1,1)(texture2d)(float,float,float,float) $tex.xyzw, $pos.xy, t61.xyzw\n
ld_aoffimmi_indexable(0,1,0)(texture2d)(float,float,float,float) $pos.w, $pos.xy, t61.xyzw\n
add $tex.x, $tex.x, $pos.w\n
ge $pos.w, $tex.x, l(0.500000)\n
discard_nz $pos.w\n
mov o0.xyzw, $tex.xyzw\n
${done}
""")
            if case == "translated_bits":
                text(mods / "translate.ini", r"""[ShaderRegexBits]
shader_model = ps_5_0
temps = i
[ShaderRegexBits.Pattern]
(?<ret>^\h*ret\n?)
[ShaderRegexBits.Pattern.Replace]
add o0.x, l(1065353216), l(-1.0)\n
movc o0.y, l(0x80000000), l(1.0), l(0.0)\n
ftou $i.xy, l(-1.0, 4294967296.0, 0.0, 0.0)\n
ftoi $i.zw, l(0.0, 0.0, -4294967296.0, 2147483648.0)\n
ieq $i.xyzw, $i.xyzw, l(0, 0xffffffff, 0x80000000, 0x7fffffff)\n
and $i.xy, $i.xyxx, $i.zwzz\n
and $i.x, $i.x, $i.y\n
movc o0.zw, $i.xxxx, l(0.0, 0.0, 0.0, 1.0), l(1.0)\n
${ret}
""")
            if case in ("translated_math", "translated_optional"):
                text(mods / "translate.ini", r"""[ShaderRegexArithmetic]
shader_model = ps_5_0
temps = i color dims
[ShaderRegexArithmetic.InsertDeclarations]
dcl_resource_texture2d (float,float,float,float) t61
dcl_sampler s14, mode_default
[ShaderRegexArithmetic.Pattern]
(?<ret>\h*ret\n?)
[ShaderRegexArithmetic.Pattern.Replace]
ftoi $i.x, l(0xbf800000)\n
imul null, $i.x, $i.x, l(0xfffffffd)\n
xor $i.x, $i.x, l(0x80000000)\n
iadd $i.x, $i.x, l(0x7ffffffe)\n
utof $i.y, $i.x\n
log $i.z, $i.y\n
exp $i.z, $i.z\n
sincos null, $i.w, l(0x00000000)\n
mul $i.w, $i.w, $i.z\n
resinfo_indexable(texture2d)(float,float,float,float)_uint $dims.xy, l(0x00000000), t61.xyzw\n
ult $dims.xy, l(0), $dims.xyxx\n
and $dims.z, $dims.x, $dims.y\n
if_nz $dims.z\n
sample_l_indexable(texture2d)(float,float,float,float) $color.xyzw, v1.xyxx, t61.xyzw, s14, l(0x00000000)\n
mul o0.xyzw, $color.xyzw, $i.wwww\n
else\n
mov o0.xyzw, l(0.000000, 1.000000, 0.000000, 1.000000)\n
endif\n
${ret}
""")
            if case in ("translated_tint", "translated_off", "translated_multi"):
                text(mods / "translate.ini", r"""[ShaderRegexTint]
shader_model = ps_5_0
temps = param color
filter_index = 42
pre run = CommandListTint
post run = CommandListRemember
[Constants]
global $armed = 0
[CommandListTint]
if ps == 42
    x37 = $armed
endif
[CommandListRemember]
$armed = x38
[ShaderRegexTint.InsertDeclarations]
dcl_resource_texture1d (float,float,float,float) t120
[ShaderRegexTint.Pattern]
(?<ret>\h*ret\n?)
[ShaderRegexTint.Pattern.Replace]
ld_indexable(texture1d)(float,float,float,float) ${param}.xyzw, l(37, 0), t120.xyzw\n
lt $param.y, l(1.000000), $param.x\n
if_nz $param.y\n
mov $color.xyzw, l(0.500000, 0.000000, 0.000000, 0.500000)\n
mul_sat $color.xyzw, $color.yxzw, $param.xxxx\n
else\n
mov $color.xyzw, o0.xyzw\n
endif\n
mov o0.xyzw, $color.xyzw\n
${ret}
""")
            if case.startswith("header_"):
                prefix = "" if case == "header_changed" else r"${prefix}"
                sampler = "s15" if case == "header_missing_sampler" else r"${sampler}"
                slots = (61, 62) if case == "header_chain" else (61,)
                trailing = "" if case == "header_chain" else r"(?:dcl_[^\n]*\n)*"
                text(mods / "translate.ini", "\n".join(fr"""[ShaderRegexEntry{slot}]
shader_model = ps_5_0
temps = dims value flag
[ShaderRegexEntry{slot}.InsertDeclarations]
dcl_resource_texture1d (float,float,float,float) t120
dcl_resource_texture2d (float,float,float,float) t{slot}
[ShaderRegexEntry{slot}.Pattern]
\A(?![\s\S]*^dcl_resource_\w+[^\n]*\bt{slot}\b)
(?=[\s\S]*?^dcl_sampler\h+(?<sampler>s\d+),\h*mode_default)
(?=[\s\S]*?^dcl_input_ps\h+linear\h+(?<uv>v\d+)\.xy[zw]*\n)
(?<prefix>[\s\S]*?)(?=^dcl_input_)
(?<position>dcl_input_ps_siv[^\n]+\n)?
(?<inputs>(?:dcl_[^\n]*\n)*?dcl_temps\h+\d+\n{trailing})
[ShaderRegexEntry{slot}.Pattern.Replace]
{prefix}${{position:+${{position}}}}${{inputs}}
resinfo_indexable(texture2d)(float,float,float,float) $dims.xyz, l(0), t{slot}.xyzw\n
if_nz $dims.x\n
sample_l_indexable(texture2d)(float,float,float,float) $value.w, ${{uv}}.xyxx, t{slot}.xxxx, {sampler}, l(0.000000)\n
ld_indexable(texture1d)(float,float,float,float) $flag.x, l(181, 0), t120.x\n
lt $flag.x, $value.w, $flag.x\n
discard_nz $flag.x\nendif\n
""" for slot in slots))
            if case in ("translated_clip", "translated_keep", "translated_mip"):
                address = "xywz" if case == "translated_mip" else "xyzw"
                text(mods / "translate.ini", fr"""[ShaderRegexClip]
shader_model = ps_5_0
temps = dims uv value
[ShaderRegexClip.InsertDeclarations]
dcl_resource_texture2d (float,float,float,float) t61
[ShaderRegexClip.Pattern]
(?<header>(?:dcl_[^\n]*\n)*?dcl_temps\h\d+\n)
[ShaderRegexClip.Pattern.Replace]
${{header}}
resinfo_indexable(texture2d)(float,float,float,float) $dims.xy, l(0), t61.xyzw\n
if_nz $dims.x\n
frc $uv.xy, v1.xyxx\n
mul $uv.xy, $dims.xyxx, $uv.xyxx\n
ftou $uv.xy, $uv.xyxx\n
mov $uv.zw, l(0, 0, 1, 0)\n
ld_indexable(texture2d)(float,float,float,float) $value.xyz, $uv.{address}, t61.xyzw\n
dp3 $value.w, $value.xyzx, l(0.000000, 0.750000, 0.250000, 0.000000)\n
ge $value.x, $value.w, l(0.500000)\n
discard_nz $value.x\n
endif\n
""")
            if case == "policy_role":
                text(mods / "policy.ini", """namespace = Sample
[TexturePolicy]
slot.fabric = BC5_UNORM 0, R8G8B8A8_UNORM 0

[MaterialFabric]
fabric = ResourceGreen
""")
            elif case not in ("no_policy", "explicit_no_policy", "automatic_disabled"):
                shutil.copy2(materials / "TexturePolicy.ini", mods)
            for name in ("d3dcompiler_47.dll", "dxcompiler.dll", "dxil.dll", "SPIRV-Tools-shared.dll"):
                shutil.copy2(dependencies / name, directory)
            shutil.copy2(args.dll, directory / "d3d11.dll")
            shader_variant = case if case in ("view_packed", "view_ambiguous", "unit_partial_output") else case.partition("_")[0]
            check_cache = observed or case.startswith("pair_sequence") or projected_raw or flow or pair_shader != "pair" or case.startswith(("modulated_product_", "modulated_dot_", "modulated_translate_", "outputs_", "ir_chain_", "translated_raw", "header_", "guard_", "predicate_", "combined_", "prior_", "offset_", "dither_", "limits_", "unit_", "matrix_", "view_")) or case in ("translated_tint", "translated_cube", "translated_array",
                                   "translated_offset", "translated_offset_rg", "translated_dead", "translated_buffer", "modulated_vertex_buffer", "inferred_normal",
                                   "modulated_rotate_vector", "modulated_rotate_split",
                                   "modulated_override", "modulated_auto", "pair_auto", "uv_auto_gradient",
                                   "direct_update_gradient", "pair_update", "pair_blend_swap",
                                   "modulated_update_order", "modulated_update_exclusive", "modulated_update_alias", "modulated_update_conflict",
                                   "modulated_chain_both", "modulated_chain_callback", "modulated_chain_reverse",
                                   "modulated_chain_reverse_three", "modulated_alias", "modulated_alias_callback", "modulated_vertex_offset")
            write_config = [sys.executable, harness / "common/make_ini.py", directory / "d3dx.ini",
                            "Loader.target=harness.exe", "Loader.require_admin=false",
                            "System.check_foreground_window=0", "System.skip_early_includes_load=0",
                            "Rendering.track_region_hashes=1", f"Hunting.vk_dump_hashes={int(not check_cache)}",
                            f"Hunting.dx12_dump_hashes={int(not check_cache)}",
                            *(["Rendering.ini_params=3"] if case == "modulated_dot_shared" else []),
                            *(["Rendering.ini_params=-1"] if case == "automatic_no_params" else []),
                            *(["Rendering.ini_params=118"] if case.startswith("modulated_rotate_") and case != "modulated_rotate_other_slot" else []),
                            "Rendering.material_uv=30" if case == "unavailable_uv" else "Rendering.material_uv=-1",
                            f"Rendering.material_color_sample={sample}",
                            f"Rendering.material_target={target}",
                            *([] if auxiliary is None else [f"Rendering.material_bloom_target={auxiliary}"]),
                            "Logging.unbuffered=1", "Logging.log_level=info",
                            "System.config_initialization_delay=0"]
            subprocess.run(write_config, check=True)
            prior = case.startswith("prior_") and case != "prior_missing"
            product = case.startswith("modulated_product_") and case != "modulated_product_missing"
            if prior or product or observed:
                if observed:
                    sources = {"pair_update_right": ("right",), "pair_update_conflict": ("left", "right"),
                               "pair_update_evicted": ("left", "right"), "pair_swap_mismatch": ("other",)}.get(case, ("left",))
                elif product:
                    sources = {"modulated_product_packed": ("packed",),
                               "modulated_product_selected": ("selected",),
                               "modulated_product_indexed": ("indexed",),
                               "modulated_product_indexed_y": ("indexed",),
                               "modulated_product_wrong_layout": ("packed",),
                               "modulated_product_different": ("different",),
                               "modulated_product_conflict": ("split", "packed")}.get(case, ("split",))
                else:
                    sources = {"prior_bounded": ("bounded",), "prior_conflict": ("free", "bounded")}.get(case, ("free",))
                # Resolve D3DCompiler from the same directory as the native harness.
                seed = shutil.copy2(scope, directory / "seed.exe")
                for source in sources:
                    shutil.copy2(out / (f"{api}-{source}.shdr" if product else "vs.bin"), directory / "vs.bin")
                    pixel = f"{api}-{source}.shdr" if observed else "ps.bin" if product else f"prior-{source}.bin"
                    shutil.copy2(out / pixel, directory / "ps.bin")
                    if case == "prior_conflict":
                        shader_hash = fnv64((directory / "ps.bin").read_bytes())
                        with paused_harness([seed, "dx11-cache", directory / "d3d11.dll", directory], directory):
                            deadline = time.monotonic() + 5
                            while not any((directory / "ShaderCache").rglob(f"{shader_hash}-00000070-*.bin")):
                                if time.monotonic() > deadline:
                                    raise AssertionError(f"Missing cached guard shader {source}")
                                time.sleep(0.01)
                    elif case != "pair_update_evicted" or source == "left":
                        execute(seed, ["dx11", directory / "d3d11.dll", directory], directory)
                    if case not in ("pair_update_evicted", "pair_update_observed"):
                        continue
                    observation = directory / "ShaderCache/Observations/dx11.bin"
                    if case == "pair_update_evicted" and source == "left":
                        observation.unlink()
                        execute(seed, ["dx11", directory / "d3d11.dll", directory], directory)
                    else:
                        # Remove the snapshot between configuration loading and the cached left or conflicting right shader.
                        with paused_harness([seed, "dx11-sync", directory / "d3d11.dll", directory], directory):
                            observation.unlink()
                if case == "prior_conflict":
                    cache = directory / "ShaderCache"
                    snapshot = cache / "Observations/dx11.bin"
                    entries = list(cache.rglob("*-00000070-*.bin"))
                    if len(entries) != 2:
                        raise AssertionError("Expected both DX11 guard shaders to be cached")
                    cold = snapshot.read_bytes()
                    for order in (sources, sources[::-1]):
                        snapshot.unlink()
                        for source in (*order, order[0]):
                            shutil.copy2(out / f"prior-{source}.bin", directory / "ps.bin")
                            execute(seed, ["dx11", directory / "d3d11.dll", directory], directory)
                        if snapshot.read_bytes() != cold:
                            raise AssertionError(f"{api}: warm guard conflict changed in order {order}")
                    snapshot.unlink()
                    ready = Barrier(len(sources), timeout=30)

                    def replay(source):
                        inputs = directory / source
                        inputs.mkdir(exist_ok=True)
                        shutil.copy2(out / "vs.bin", inputs)
                        shutil.copy2(out / f"prior-{source}.bin", inputs / "ps.bin")
                        with paused_harness([seed, "dx11-sync", directory / "d3d11.dll", inputs], directory):
                            ready.wait()

                    with ThreadPoolExecutor(len(sources)) as pool:
                        list(pool.map(replay, sources))
                    if snapshot.read_bytes() != cold:
                        raise AssertionError(f"{api}: concurrent guard replay lost evidence")
                if case == "prior_changed":
                    rule = mods / "prior.ini"
                    text(rule, rule.read_text().replace("if_z $flag.x", "if_nz $flag.x"))
            translation = {"modulated_translate_chain": "chain", "modulated_translate_last": "chain",
                           "modulated_translate_parallel": "parallel"}.get(case)
            if api == "dx11":
                exe = scope
                shader = None
                if direct_output:
                    shader = "output"
                elif case.startswith("efmi_"):
                    shader = "clipped" if case.endswith("_clipped") else "shadow"
                elif case == "wwmi_eye":
                    shader = "eye"
                elif case == "integer_target":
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
                if case.startswith("modulated_product_"):
                    name = "vs_selected.spv" if case in ("modulated_product_selected", "modulated_product_wrong_layout") else "vs_product.spv"
                    shutil.copy2(harness / "vk/bin" / name, directory / "vs.spv")
                if case.startswith("modulated_dot_"):
                    shader = "vs_dot_swapped.spv" if case == "modulated_dot_swapped" else "vs_dot.spv"
                    shutil.copy2(harness / "vk/bin" / shader, directory / "vs.spv")
                if case.startswith("modulated_translate_"):
                    shader = f"vs_translation_{translation}.spv" if translation else "vs_translation.spv"
                    shutil.copy2(harness / "vk/bin" / shader, directory / "vs.spv")
                if packed:
                    shutil.copy2(harness / "vk/bin" / f"ps_{case}.spv", directory / "ps.spv")
                elif capture_outputs:
                    shutil.copy2(harness / "vk/bin/ps_outputs.spv", directory / "ps.spv")
                elif bloom or read_secondary or case == "outputs_primary":
                    shutil.copy2(harness / "vk/bin/ps_mrt.spv", directory / "ps.spv")
                if case in ("signal_buffer", "signal_expire"):
                    shutil.copy2(harness / "vk/bin/ps_signal.spv", directory / "ps.spv")
                if bias:
                    shutil.copy2(harness / "vk/bin/ps_bias.spv", directory / "ps.spv")
                if direct_output:
                    shutil.copy2(harness / "vk/bin/ps_direct.spv", directory / "ps.spv")
                if case == "branch_emission":
                    shutil.copy2(harness / "vk/bin/ps_branch.spv", directory / "ps.spv")
                if case.startswith("modulated_"):
                    shutil.copy2(harness / "vk/bin/ps_modulated.spv", directory / "ps.spv")
                if case == "translated_multi":
                    shutil.copy2(harness / "vk/bin/ps_multi.spv", directory / "ps.spv")
                if case in ("inferred_normal", "ambiguous_normal"):
                    shader = "ps_normal.spv" if case == "inferred_normal" else "ps_ambiguous.spv"
                    shutil.copy2(harness / "vk/bin" / shader, directory / "ps.spv")
                # Vulkan compiles patched pipelines asynchronously after the first draw.
                options = ["--pool", "--immediate", "--frames", "60", "--min-seconds", "0.5"]
                if case.startswith("uv_"):
                    shutil.copy2(harness / "vk/bin/ps_uv.spv", directory / "ps.spv")
                if case.startswith(("guard_", "predicate_", "combined_", "prior_", "offset_", "dither_", "limits_", "unit_", "matrix_", "view_")):
                    shutil.copy2(harness / "vk/bin" / ("ps_unnormalized.spv" if case == "matrix_unnormalized" else f"ps_{shader_variant}.spv"), directory / "ps.spv")
                if case.startswith("view_"):
                    shutil.copy2(harness / "vk/bin/vs_view.spv", directory / "vs.spv")
                if case.startswith("decode_"):
                    shader = "ps_decode_blue.spv" if case == "decode_blue" else "ps_decode.spv"
                    shutil.copy2(harness / "vk/bin" / shader, directory / "ps.spv")
                if pair:
                    gap_shader = case in ("pair_gap_reference", "pair_gap_original", "pair_sequence_gap", "pair_sequence_reordered")
                    shader = "pair_gap" if gap_shader else pair_shader
                    shutil.copy2(harness / "vk/bin" / f"ps_{shader}.spv", directory / "ps.spv")
                    options.append("--material-srgb" if case == "pair_srgb" else "--material-pair")
                if read_secondary:
                    options.append("--material-secondary")
                if bias:
                    options.append("--material-array")
                for name in ("tri_vb.buf", "tri_ib.buf"):
                    shutil.copy2(harness / "vk/case/Mods" / name, mods)
                trigger = VK_TRIGGER.format(stage="ps" if flow or chain_callback or case in ("inferred_normal", "ambiguous_normal") else "vs")
                slot = 0
            else:
                exe = shutil.copy2(harness / "dx12/bin/harness.exe", directory)
                options = ["frames=8", "passes=1", "meshes=70", "dump=picture.bmp"]
                if api == "dxil":
                    options += ["dxil", "late-pipelines"]
                if case in ("inferred_normal", "ambiguous_normal"):
                    options.append("material-normal" if case == "inferred_normal" else "material-ambiguous")
                if case.startswith("modulated_product_"):
                    if case.startswith("modulated_product_indexed") or case in ("modulated_product_selected", "modulated_product_wrong_layout"):
                        kind = "indexed" if case.startswith("modulated_product_indexed") else "selected"
                        shutil.copy2(out / f"dxil-{kind}.shdr", directory / "product.shdr")
                        options.append(f"material-product-{kind}")
                    else:
                        options.append("material-product")
                if case.startswith("modulated_dot_"):
                    options.append({"modulated_dot_swapped": "material-dot-swapped",
                                    "modulated_dot_shared": "material-dot-shared"}.get(case, "material-dot"))
                if case.startswith("modulated_translate_"):
                    options.append(f"material-translation-{translation}" if translation else "material-translation")
                if packed:
                    options.append("material-outputs-conflict" if case == "outputs_conflict" else "material-outputs-packed")
                elif capture_outputs:
                    options.append("material-outputs")
                elif bloom or case == "outputs_primary" or case.startswith("direct_reordered"):
                    options.append("material-mrt")
                if direct_output:
                    options.append("material-direct")
                if case.startswith("uv_"):
                    options.append("material-uv")
                if case.startswith(("guard_", "predicate_", "combined_", "prior_", "offset_", "dither_", "limits_", "unit_", "matrix_", "view_")):
                    options.append("material-unnormalized" if case == "matrix_unnormalized" else "material-" + shader_variant.replace("_", "-"))
                if case.startswith("decode_"):
                    options.append("material-decode-blue" if case == "decode_blue" else "material-decode")
                if pair:
                    options.append(f"material-{pair_shader}")
                if case.startswith("modulated_"):
                    options.append("material-modulated")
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
            if case in ("translated_cube", "translated_array", "matrix_levels"):
                cube = case != "translated_array"
                # Only the +Z face or array layer 1 is green.
                header = mask[:128]
                struct.pack_into("<II4s20x", header, 76, 32, 4, b"DX10")
                struct.pack_into("<I", header, 112, 0xfe00 if cube else 0)
                header += struct.pack("<5I", 28, 3, 4 if cube else 0, 1 if cube else 2, 0)
                layers = [(mods / f"{color}.dds").read_bytes()[128:] for color in ("red", "green")]
                indices = (0, 0, 0, 0, 1, 0) if cube else (0, 1)
                (mods / "green.dds").write_bytes(header + b"".join(layers[i] for i in indices))
            if case == "translated_offset_rg":
                # R8G8 has a default alpha of one even outside the texture.
                header = mask[:128]
                struct.pack_into("<I", header, 20, struct.unpack_from("<I", header, 16)[0] * 2)
                struct.pack_into("<II4s20x", header, 76, 32, 4, b"DX10")
                header += struct.pack("<5I", 49, 3, 0, 1, 0)
                (mods / "green.dds").write_bytes(header + b"\x00\xff" * ((len(mask) - 128) // 4))
            if case.endswith("_gradient"):
                # A uniform texture hides reads from the wrong input signature element.
                mask[128:128 + 64 * 4] = bytes(channel for i in range(64) for channel in (4 * i, 255 - 4 * i, 64, 255))
                (mods / "green.dds").write_bytes(mask)
            if case.startswith("color_second"):
                slot = 1 - slot
            red = f"ps-t{slot} = ref ResourceRed\n"
            draw = "drawindexedinstanced = 3, INSTANCE_COUNT, 0, 0, FIRST_INSTANCE" if api == "vk" else "draw = from_caller"
            raw = red + "ps-u5 = ref Resource\\Raw\\Words\npost ps-u5 = null"
            if case in ("translated_raw_write", "translated_raw_clear", "direct_projected_write"):
                if api == "dxil":
                    raw += "\nhandling = skip"
                raw += f"\nz163 = 1\n{draw}"
                if case == "translated_raw_clear":
                    raw += "\nclear = ps-u5 0"
                raw += "\nz163 = 0"
                if api == "dxil":
                    raw += f"\n{draw}"
            shift = red + "material_color = MaterialColor"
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
            if case in ("wwmi_pass", "split_pass"):
                text(mods / "profile.ini", f"""namespace = WWMI_Materials
[TextureLayoutCharacter]
match = ps-t{slot}->width <= 0
filter_index = 1718.1
ps-t{slot} = diffuse
""")
            if case.startswith("efmi_") or case == "wwmi_eye":
                game = "WWMI" if case == "wwmi_eye" else "EFMI"
                if game == "WWMI":
                    layout = """match = ps->sample_bias(3) == ps->sample_bias(4) && ps->sample_bias(3) > ps->sample_bias(2)
filter_index = 1718.1
ps-t[ps->sample_bias(3)] = diffuse"""
                else:
                    layout = """match = ps->target_count == 2 && ps->discard_count == 2 && ps->sample_after_discard(2, 1) >= 0
filter_index = 1718.1
ps-t[ps->sample_after_discard(2, 0)] = diffuse
match = ps->target_count == 1 && ps->sample_bias(0) == 0 && ps->discard_count == 1
filter_index = 1718.2
ps-t0 = discard_map"""
                text(mods / "layout.ini", f"namespace = {game}_Materials\n[TextureLayoutCharacter]\n{layout}\n")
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
                "direct_projected_write": raw,
                "direct_projected_read": raw,
                "direct_sample": "material_textures = MaterialDirect",
                "direct_source_gradient": "ps-t0 = ref ResourceGreen",
                "direct_inferred_gradient": red + "ps-t61 = ResourceGreen",
                "direct_update_gradient": red + "ps-t61 = ResourceGreen",
                "direct_flow_live": red,
                **dict.fromkeys(("direct_flow_resources", "direct_flow_inherit", "direct_flow_shadow"), red + "ps-t61 = ResourceGreen"),
                **dict.fromkeys(("direct_flow_branch_bound", "direct_flow_branch_rollback"),
                                red + "ps-t61 = ResourceGreen\nps-t63 = ResourceRed"),
                "direct_flow_branch_missing": red + "ps-t61 = ResourceGreen\nps-t63 = null",
                **dict.fromkeys(("direct_flow_type_uint", "direct_flow_type_mask", "direct_flow_type_bound"),
                                red + "ps-t61 = ResourceGreen\nps-t62 = ResourceRed"),
                "direct_flow_type_empty": red + "ps-t61 = ResourceGreen\nps-t62 = null",
                "direct_flow_raw": red + "ps-t61 = ResourceGreen\nps-t127 = Resource\\Adjust\\Bias\nps-u6 = ref Resource\\Adjust\\Words\npost ps-u6 = null",
                **dict.fromkeys(("direct_flow_dead", "direct_flow_invalid", "direct_flow_separate", "direct_flow_unused",
                                 "direct_flow_branch_dead"),
                                red + "if ps != 42\n    ps-t61 = ResourceGreen\nendif"),
                "modulated_inferred_gradient": red + "ps-t61 = ResourceGreen",
                "uv_reference_gradient": "ps-t0 = ref ResourceGreen",
                "uv_auto_gradient": red + "ps-t61 = ResourceGreen",
                "uv_original": red,
                "uv_unbound": red + "ps-t61 = null",
                "uv_wrong_sign": red + "ps-t61 = ResourceGreen",
                "uv_changed": red + "ps-t61 = ResourceGreen",
                "decode_red": red,
                "decode_green": "ps-t0 = ref ResourceGreen",
                "decode_auto": red + "ps-t61 = ResourceGreen",
                "decode_unbound": red + "ps-t61 = null",
                "decode_blue": "ps-t0 = ref ResourceGreen\nps-t61 = ResourceRed",
                **dict.fromkeys(("pair_original", "pair_gap_original"), red + "ps-t1 = ref ResourceRed"),
                **dict.fromkeys(("guard_limit", "guard_unproven", "guard_threshold", "guard_wrong_threshold"), red + "x181 = 1"),
                **dict.fromkeys(("offset_on", "offset_invalid"), red + "x181 = 1"),
                "offset_off": red + "x181 = 0",
                "offset_first": "ps-t0 = ref ResourceMagenta\nx181 = 1",
                "offset_second": "ps-t0 = ref ResourceGreen\nx181 = 1",
                "guard_limit_off": red + "x181 = 0",
                "guard_discard": "ps-t0 = ref ResourceBlue\nx181 = 1",
                "guard_discard_off": "ps-t0 = ref ResourceBlue\nx181 = 0",
                "guard_both": "ps-t0 = ref ResourceMagenta\nx181 = 1",
                **dict.fromkeys(("predicate_first", "predicate_wrong_lane", "predicate_ambiguous"), red + "x181 = 1"),
                **dict.fromkeys(("prior_free", "prior_missing", "prior_conflict"), red + "x181 = 1"),
                "prior_bounded": "ps-t0 = ref ResourceGreen\nx181 = 1",
                **dict.fromkeys(("prior_off", "prior_changed"), red + "x181 = 0"),
                "combined_keep": "ps-t0 = ref ResourceMagenta\nx181 = 0",
                "combined_wrong_clip": "ps-t0 = ref ResourceMagenta\nx181 = 1",
                **dict.fromkeys(("combined_apply", "combined_wrong_limit", "combined_missing_middle"), red + "x181 = 1"),
                **dict.fromkeys(("predicate_off", "combined_off"), red + "x181 = 0"),
                "predicate_second": "ps-t0 = ref ResourceMagenta\nx181 = 1",
                **dict.fromkeys(("pair_repeat_edit", "pair_repeat_swap", "pair_repeat_both", "pair_repeat_ambiguous",
                                 "pair_repeat_requires", "pair_repeat_missing", "pair_repeat_excludes"),
                                red + "ps-t62 = ResourceBlue"),
                **dict.fromkeys(("pair_dynamic_auto", "pair_dynamic_update", "pair_dynamic_same", "pair_dynamic_wrong_row",
                                 "pair_dynamic_changed_bias", "pair_repeat_ordered", "pair_scaled_ordered", "pair_scaled_wrong_lane"),
                                red + "ps-t1 = ref ResourceRed\nps-t61 = ResourceGreen\nps-t62 = ResourceBlue"),
                "pair_scaled_edit": "ps-t0 = ref ResourceGreen\nps-t1 = ref ResourceRed",
                **dict.fromkeys(("pair_update", "pair_update_ambiguous", "pair_update_observed", "pair_update_right", "pair_update_order",
                                 "pair_update_conflict", "pair_update_evicted"), red + "ps-t1 = ref ResourceRed\nx169 = 1"),
                **dict.fromkeys(("pair_swap_observed", "pair_swap_mismatch"), red + "ps-t1 = ref ResourceRed\nps-t61 = ResourceGreen"),
                **dict.fromkeys(("pair_both", "pair_gap_reference"), "ps-t0 = ref ResourceGreen\nps-t1 = ref ResourceBlue"),
                "pair_green": "ps-t0 = ref ResourceGreen\nps-t1 = ref ResourceGreen",
                **dict.fromkeys(("pair_red_blue", "pair_blend_swap", "pair_blend_sources", "pair_blend_wrong_weight",
                                 "pair_blend_fixed"), red + "ps-t1 = ref ResourceBlue"),
                "pair_second": "ps-t0 = ref ResourceRed\nps-t1 = ref ResourceGreen",
                "pair_first": "ps-t0 = ref ResourceGreen\nps-t1 = ref ResourceRed",
                "pair_original_format": """PoolViews[0:1] = ref ps-t[0:1]
ps-t1 = null
if ps-t1->format < 0 && PoolViews[1]->format == 28 && ps->srv_original_format(1) == 28 && ps->srv_original_format(128) == -1
    ps-t0 = ref ResourceGreen
endif
ps-t1 = ref ResourceRed""",
                "pair_srgb": """if ps-t0->format == 28 && ps-t1->format == 29
    PoolViews[0:1] = ref ps-t[0:1]
    ps-t1 = null
    if ps-t1->format < 0 && ps-t0->format == 28
        ps-t1 = ref PoolViews[1]
        if ps-t1->format == 29 && ps-t1->width == 2 && ps-t1->mips == 1 && ps-t1->array == 2
            ps-t0 = ref ResourceGreen
        endif
    endif
endif
ps-t1 = ref ResourceRed""",
                **dict.fromkeys(("pair_sequence", "pair_sequence_gap", "pair_sequence_invalid", "pair_sequence_wrong_gate",
                                 "pair_sequence_same", "pair_sequence_distinct", "pair_sequence_alias", "pair_sequence_hidden",
                                 "pair_sequence_removed", "pair_sequence_duplicate", "pair_sequence_bounded", "pair_sequence_reordered"),
                                red + "ps-t1 = ref ResourceRed\nps-t61 = ResourceGreen\nps-t62 = ResourceBlue\nx169 = 1"),
                "pair_sequence_wildcard": red + "ps-t1 = ref ResourceRed\nps-t61 = ResourceRed\nps-t62 = ResourceBlue\nx169 = 1",
                "pair_sequence_mask": red + "ps-t1 = ref ResourceRed\nps-t61 = ResourceMask\ny169 = 1",
                "pair_sequence_color": red + "ps-t1 = ref ResourceRed\nps-t61 = ResourceGreen\ny169 = 1",
                "pair_sequence_unbound": red + "ps-t1 = ref ResourceRed\nps-t61 = ResourceGreen\nps-t62 = null\nx169 = 1",
                "pair_sequence_off": red + "ps-t1 = ref ResourceRed\nps-t61 = ResourceGreen\nps-t62 = ResourceBlue\nx169 = 0",
                "pair_auto": red + "ps-t1 = ref ResourceRed\nps-t61 = ResourceGreen\nps-t62 = ResourceBlue",
                "pair_unbound": red + "ps-t1 = ref ResourceRed\nps-t61 = ResourceGreen\nps-t62 = null",
                "pair_invalid_second": red + "ps-t1 = ref ResourceRed\nps-t61 = ResourceGreen\nps-t62 = ResourceBlue",
                "modulated_blue": "ps-t0 = ref ResourceBlue",
                "modulated_alias": red + "material_textures = MaterialFabric\nps-t62 = ResourceBlue",
                "modulated_alias_callback": red + "material_textures = MaterialFabric",
                "modulated_alias_callback_switch": red + f"""material_textures = MaterialFabric
$restored = 0
{draw}
material_textures = null
if $restored == 0 || ps == 42
    ps-t0 = ResourceBlue
endif""",
                "modulated_alias_direct": red + "material_textures = MaterialFabric\nps-t61 = ResourceBlue",
                "modulated_alias_unbound": red + "material_textures = MaterialFabric\nps-t62 = null",
                "modulated_alias_lane": red + "material_textures = MaterialFabric\nps-t62 = ResourceBlue",
                "modulated_alias_overwritten": "material_textures = MaterialFabric\n" + red + "ps-t62 = ResourceBlue",
                "modulated_alias_reset": red + "material_textures = MaterialFabric\nmaterial_textures = null\nps-t62 = ResourceBlue",
                "modulated_chain_both": red + "ps-t61 = ResourceGreen\nps-t62 = ResourceBlue",
                "modulated_chain_callback": red + "ps-t61 = ResourceGreen",
                "modulated_chain_reverse": red + "ps-t61 = ResourceGreen",
                "modulated_chain_reverse_three": "ps-t0 = ref ResourceBlue\nps-t61 = ResourceGreen\nps-t63 = ResourceRed",
                "modulated_chain_mapped": red + "ps-t61 = ResourceGreen\nps-t62 = ResourceBlue",
                "modulated_chain_only": red + "ps-t61 = null\nps-t62 = ResourceBlue",
                "modulated_chain_unbound": red + "ps-t61 = ResourceGreen\nps-t62 = null",
                "modulated_chain_invalid": red + "ps-t61 = ResourceGreen\nps-t62 = ResourceBlue",
                "modulated_chain_empty": red + "ps-t61 = null\nps-t62 = null",
                "modulated_chain_missing": red + "ps-t61 = ResourceGreen\nps-t62 = ResourceBlue",
                "modulated_green": "ps-t0 = ref ResourceGreen",
                "modulated_red": red,
                **dict.fromkeys(("modulated_update", "modulated_update_fixed", "modulated_update_order",
                                 "modulated_update_exclusive"), red + "x169 = 1"),
                "modulated_update_alias": red + "material_textures = MaterialFabric",
                "modulated_update_conflict": red + "ps-t61 = ResourceGreen\nx169 = 1",
                "modulated_update_off": red + "x169 = 0",
                "modulated_vertex_offset": red + "x169 = 0.25",
                "modulated_vertex_buffer": red + r"""vs-t61 = Resource\Vectors\Values
ps-t61 = Resource\Vectors\Scale""",
                "modulated_vertex_wrong_lane": red + "x169 = 0.25",
                "modulated_vertex_ambiguous": red + "x169 = 0.25",
                "modulated_vertex_reference": red,
                "modulated_dot_on": red + "x169 = 0.25",
                **dict.fromkeys(("modulated_product_packed", "modulated_product_selected", "modulated_product_indexed",
                                 "modulated_product_wrong_layout"), red + "x169 = 0.125"),
                **dict.fromkeys(("modulated_product_split", "modulated_product_missing", "modulated_product_indexed_y",
                                 "modulated_product_conflict", "modulated_product_different",
                                 "modulated_product_cross_lane"), red + "x169 = 0.25"),
                "modulated_dot_shared": red + "x169 = 0.1875\ny169 = 0.0625",
                "modulated_dot_swapped": red + "x169 = 0.25",
                "modulated_dot_missing_row": red + "x169 = 0.25",
                "modulated_translate_on": red + "x169 = 0.25",
                "modulated_translate_chain": red + "x169 = 0.25",
                "modulated_translate_last": red + "x169 = 0.25",
                "modulated_translate_parallel": red + "x169 = 0.25",
                "modulated_translate_off": red + "x169 = 0",
                "modulated_translate_wrong_row": red + "x169 = 0.25",
                "modulated_rotate_reference": red,
                "modulated_rotate_vector": red + "x169 = 1",
                "modulated_rotate_split": red,
                "modulated_rotate_off": red + "x169 = 0",
                "modulated_rotate_missing": red + "x169 = 1",
                "modulated_rotate_duplicate": red + "x169 = 1",
                "modulated_rotate_other_slot": red + "x169 = 1",
                "modulated_override": red + "ps-t61 = ResourceGreen",
                "modulated_auto": red + "ps-t61 = ResourceGreen",
                "modulated_wrong_input": red + "ps-t61 = ResourceGreen",
                "modulated_fixed_temp": red + "ps-t61 = ResourceGreen",
                "modulated_unbound": red + "ps-t61 = null",
                "modulated_changed_uv": red + "ps-t61 = ResourceGreen",
                "bias_override_level": "ps-t0 = ref ResourceGreen\nps-t61 = ResourceRed",
                "bias_override_ambiguous": "ps-t0 = ref ResourceGreen\nps-t61 = ResourceRed",
                "bias_inferred": "ps-t0 = ref ResourceGreen\nps-t61 = ResourceRed",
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
                "automatic_disabled": "material = MaterialBody",
                "automatic_no_params": "material = MaterialBody",
                "invalid_roles": "run = CommandListLayout\nmaterial_textures = MaterialResolved",
                "sample_cache": "material_textures = MaterialFirst",
                "sample_offset": "material_textures = MaterialFirst",
                "sample_output": "material_textures = MaterialFirst",
                "wwmi_pass": fr"""ps-t{slot} = null
material_textures = MaterialCharacter
if ps->material_pass(TextureLayout\WWMI_Materials\Character) != 1718.1
    material_textures = null
endif""",
                "split_pass": fr"""ps-t{slot} = null
if ps->material_pass(TextureLayout\WWMI_Materials\Character) == 1718.1
    run = CommandListChild
endif""",
                "other_set": "ResourceSelectedDiffuse = ref ResourceAlbedo\nmaterial_textures = MaterialVulkan",
                "repeated_helper": "ResourceSelectedDiffuse = ref ResourceAlbedo\n" + (
                    "material_textures = MaterialVulkan\n" if api == "vk" else "material_textures = MaterialHelper\n") * 2,
                "slot_override": """material_textures = MaterialDiffuseMask
if ps->material_slot(diffuse) >= 0
    ps-t[ps->material_slot(diffuse)] = ref ResourceAlbedo
endif""",
                "forward": "run = CommandListChoose\nrun = CommandListBind",
                "forward_clear": "run = CommandListChoose\nrun = CommandListBind\nrun = CommandListBind",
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
                "color_variable": red + "material_color = MaterialVariableColor",
                "chain_apply": "",
                "chain_rollback": "",
                **dict.fromkeys(("limits_both", "limits_unknown"), red + "x181 = 1\ny181 = 1"),
                "limits_off": red + "x181 = 0\ny181 = 0",
                **dict.fromkeys(("dither_on", "dither_invalid"), red + "x181 = 1\ny181 = 0"),
                "dither_routed": red + "x181 = 0\n" + r"run = CommandList\Trim\Run",
                "dither_off": red + "x181 = 0\ny181 = 0",
                "dither_mask": red + "x181 = 1\ny181 = 1\nps-t61 = ResourceGreen",
                "dither_pass": red + "x181 = 1\ny181 = 1\nps-t61 = ResourceRed",
                "limits_partial": red + "x181 = 1\ny181 = 0",
                **dict.fromkeys(("view_relative", "view_packed", "view_ambiguous", "view_wrong_axis", "view_incomplete", "view_unmatched", "view_no_init"), red),
                **dict.fromkeys(("unit_capture", "unit_partial_output", "unit_wrong_bound", "unit_tie", "unit_unbound",
                                 "matrix_capture", "matrix_repeat", "matrix_wrong_row", "matrix_tie", "matrix_unbound", "matrix_unnormalized"), red + "x181 = 1"),
                "matrix_defined": red + "x181 = 1\ny181 = 0",
                "matrix_undefined": red + "x181 = 1\ny181 = 1",
                **dict.fromkeys(("matrix_mask", "matrix_levels"), red + "ps-t61 = ResourceGreen"),
                "inferred_normal": "",
                "ambiguous_normal": "if ps == 42\n    ps-t0 = ResourceGreen\nendif",
                "projected": "ps-t61 = ResourceGreen",
                "projected_missing": "ps-t61 = ResourceGreen",
                "translated_math": "ps-t61 = ResourceGreen",
                "translated_bits": red,
                **dict.fromkeys(("outputs_capture", "outputs_capture_secondary", "outputs_wrong_source", "outputs_packed", "outputs_conflict",
                                 "outputs_out_of_range", "outputs_primary", "outputs_secondary", "outputs_missing"), ""),
                "ir_chain_kill": "ps-t61 = ResourceGreen",
                "ir_chain_keep": "ps-t61 = ResourceGreen",
                "ir_chain_invalid": "ps-t61 = ResourceGreen",
                "translated_optional": "x37 = 1",
                "translated_offset": "ps-t61 = ResourceGreen",
                "translated_offset_rg": "ps-t61 = ResourceGreen",
                "translated_dead": red,
                "translated_buffer": red + r"ps-t61 = Resource\Vectors\Values",
                "translated_raw": raw,
                "translated_raw_dynamic": raw + "\nz163 = 8",
                "translated_raw_write": raw,
                "translated_raw_clear": raw,
                "translated_raw_atomic": raw,
                "translated_raw_preserve": raw + "\nz163 = 0",
                "translated_raw_unaligned": raw,
                "translated_cube": "ps-t61 = ResourceGreen",
                "translated_cube_mismatch": "ps-t61 = ResourceGreen",
                "translated_array": "ps-t61 = ResourceGreen",
                "translated_kill": "ps-t61 = ResourceRed",
                "translated_tint": "x38 = 3",
                "translated_multi": "if ps == 42\n    x37 = 3\nelse\n    x37 = 0\nendif",
                "translated_off": "x38 = 0",
                "translated_clip": "ps-t61 = ResourceGreen",
                "translated_mip": "ps-t61 = ResourceGreen",
                "translated_keep": "ps-t61 = ResourceRed",
                **dict.fromkeys(("header_clip", "header_missing_sampler", "header_changed"), "ps-t61 = ResourceGreen\nx181 = 0.5"),
                "header_keep": "ps-t61 = ResourceRed\nx181 = 0.5",
                "header_chain": "ps-t61 = ResourceRed\nps-t62 = ResourceGreen\nx181 = 0.5",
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
                "wwmi_eye": r"""if ps->material_pass(TextureLayout\WWMI_Materials\Character) == 1718.1
    material_textures = MaterialCharacter
endif""",
                "efmi_clipped": r"""if ps->material_pass(TextureLayout\EFMI_Materials\Character) == 1718.1
    material_textures = MaterialCharacter
endif""",
                "efmi_shadow": r"""if ps->material_pass(TextureLayout\EFMI_Materials\Character) == 1718.2
    material_textures = MaterialCharacter
endif""",
                "efmi_pending": r"""ps-t0 = ref ResourceGreen
ResourcePendingGlow = ref ResourceGreen
if ps->material_pass(TextureLayout\EFMI_Materials\Character) == 1718.2
    material_effects = MaterialCharacterGlow
    ResourcePendingGlow = null
    handling = skip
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
            if case in ("pair_original_format", "pair_srgb"):
                trigger = "[PoolViews]\npool_size = 2\n\n" + trigger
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
            if api == "vk":
                images[case] = next(line for line in result.splitlines() if line.startswith(b"picture checksum"))
            elif api == "dx11":
                primary = (directory / "primary.rgba").read_bytes()
                secondary = (directory / "secondary.rgba").read_bytes()
                images[case] = secondary if case.startswith("secondary") else primary
                if case == "sample_cache" and primary != bytes([255, 0, 0, 255]) * 256:
                    raise AssertionError("DX11: switching roles reused the wrong sample patch")
                if case == "integer_target" and secondary != bytes([11, 22, 33, 44]) * 256:
                    raise AssertionError(f"DX11: {case} overwrote an integer output")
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
            if check_cache:
                disabled_reference = {"translated_tint": "original", "modulated_auto": "modulated_red",
                                      "modulated_override": "modulated_green"}.get(case)
                checks = [((), case)]
                if disabled_reference:
                    checks = [(("Rendering.unified_shader=0",), disabled_reference), (("Rendering.unified_shader=1",), case)]
                elif case == "outputs_packed":
                    # The packed direction scores 85 and the other direction scores 60.
                    checks += [(("Rendering.unified_shader_min_score=86",), "pair_green"),
                               (("Rendering.unified_shader_min_margin=26",), "pair_green"),
                               (("Rendering.unified_shader_min_margin=25",), case),
                               (("Rendering.unified_shader_min_score=101", "Rendering.unified_shader_min_margin=-1"), case)]
                elif case == "unit_tie":
                    checks.append((("Rendering.unified_shader_min_score=0", "Rendering.unified_shader_min_margin=0"), case))
                elif case == "pair_sequence":
                    checks.append((("Rendering.unified_shader_min_score=100", "Rendering.unified_shader_min_margin=100"), case))

                def check_image(reference, settings=()):
                    if settings:
                        subprocess.run([*write_config, *settings], check=True)
                    result = execute(exe, options, directory)
                    warm = (next(line for line in result.splitlines() if line.startswith(b"picture checksum"))
                            if api == "vk" else (directory / "picture.bmp").read_bytes())
                    if warm != images[reference]:
                        raise AssertionError(f"{api}: {case} expected {reference} with {settings}")

                for settings, reference in checks:
                    check_image(reference, settings)
                if case == "pair_update_order":
                    before = mods / "before.ini"
                    disabled = before.rename(mods / "before.off")
                    check_image("pair_original")
                    execute(seed, ["dx11", directory / "d3d11.dll", directory], directory)
                    check_image("pair_first")
                    disabled.rename(before)
                    check_image("pair_second")
                if api == "dxil" and case in ("translated_tint", "modulated_translate_on", "outputs_packed"):
                    if case == "outputs_packed":
                        initial = "Rendering.unified_shader_min_margin=26"
                    else:
                        # Material sections would request pixel shader declarations even with translation off.
                        text(mods / "case.ini", f"[ResourceRed]\nfilename = red.dds\n{trigger}\n{commands[case]}\n")
                        initial = "Rendering.unified_shader=0"
                    subprocess.run([*write_config, initial, "Hunting.reload_config=NO_VK_F22"], check=True)
                    with paused_harness([exe, *options, "sync=2", "dump=reload.bmp"], directory):
                        subprocess.run(write_config, check=True)
                    if (directory / "reload.bmp").read_bytes() != images[case]:
                        raise AssertionError(f"DXIL: {case} did not patch the existing pipeline after reload")
                    if case == "translated_tint":
                        for hunting in (0, 2):
                            for stream in (False, True):
                                config = [*write_config, f"Hunting.hunting={hunting}"]
                                subprocess.run([*config, "Hunting.reload_config=NO_VK_F22"], check=True)
                                provider = mods / "translate.ini"
                                disabled = provider.rename(provider.with_suffix(".off"))
                                reload_command = [exe, *options, "geometry", "sync=2", "dump=reload.bmp"]
                                if stream:
                                    reload_command.append("stream")
                                with paused_harness(reload_command, directory):
                                    disabled.rename(provider)
                                    subprocess.run(config, check=True)
                                if (directory / "reload.bmp").read_bytes() != images[case]:
                                    raise AssertionError(f"DXIL: late provider failed with hunting={hunting}, stream={stream}")
                        subprocess.run([*write_config, "Hunting.hunting=0"], check=True)
                        execute(exe, [*options, "recreate-pipelines", "dump=recreated.bmp"], directory)
                        if (directory / "recreated.bmp").read_bytes() != images[case]:
                            raise AssertionError("DXIL: re-registered shader lost its patch or commands")
        if api in ("dxil", "vk") and images["modulated_rotate_reference"] == images["modulated_red"]:
            raise AssertionError(f"{api}: the rotation reference did not move the geometry")
        if api in ("dxil", "vk") and images["modulated_vertex_reference"] == images["modulated_red"]:
            raise AssertionError(f"{api}: the vertex offset reference did not move the geometry")
        if api in ("dxil", "vk") and len({images["modulated_red"], images["modulated_green"], images["modulated_blue"]}) != 3:
            raise AssertionError(f"{api}: each sample fallback must have a distinct reference image")
        if api in ("dxil", "vk") and len({images["uv_original"], images["uv_reference_gradient"], images["direct_source_gradient"]}) != 3:
            raise AssertionError(f"{api}: UV references must distinguish the original, direct and displaced samples")
        if api in ("dxil", "vk") and images["decode_red"] == images["decode_green"]:
            raise AssertionError(f"{api}: decoded normals must distinguish the source and replacement")
        if api in ("dxil", "vk") and len({images["pair_original"], images["pair_first"], images["pair_second"], images["pair_both"]}) != 4:
            raise AssertionError(f"{api}: paired samples must distinguish the two texture bindings")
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
        differences = [f"{case} differs from {expected}" for expected, cases in comparisons.items()
                       for case in cases if images[case] != images[expected]]
        if differences:
            raise AssertionError(f"{api}: {', '.join(differences)}")
        print(f"{api}: texture selection, restoration, cutout, emission, color and compatibility passed")


if __name__ == "__main__":
    main()
