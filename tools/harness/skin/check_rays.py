"""Match feature flags to the DX12 options. Use --runtime for a trace-free run, otherwise enable both trace options."""

from copy import deepcopy
import json
from pathlib import Path
import struct
import subprocess
import sys

here = Path(__file__).resolve().parent
sys.path.insert(0, str(here.parent / "dx12"))
from analyze_rays import analyze_events, cache_window, material_candidate, projected_mesh_status, projection_outcome, read_raster
sys.path.insert(0, str(here.parent / "shader-scope"))
from check import fnv64

run = here / "run"
trace = run / "dx12_rays.jsonl"
mod = run / "Mods" / "skin"


def capture(mode, expected, command="rays", probe=(), *, pose=False, registration_result=1, short_indices=False,
            toggle_pose=False, delayed_presents=0, alias_texture=False, written_deltas=False, require_mod_id=False,
            raster_pose=False, shape_keys=False, search_hits=False, frames=2, hide_section=False, check_vertex_view=False,
            remap=False, pixel_patch=False, skip_only=False, hide_all=False, native_section=False, raster_guards=False, wide=False, short_tail=False, large_mesh=False):
    options = ["auxiliary"] if probe and "auxiliary" in probe else []
    subprocess.run([sys.executable, here / "make_mod.py", mod, str(mode), *options], check=True)
    if short_tail:
        (mod / "short.buf").write_bytes((mod / "ib.buf").read_bytes()[:12 * 2])
        with (mod / "skin.ini").open("a") as ini:
            ini.write("""
[ResourceShortIB]
type = Buffer
format = DXGI_FORMAT_R16_UINT
filename = short.buf
""")
    registration = mode == 71
    if not probe:
        (mod / "palette.ini").write_text("""namespace = WWMIv1
[Constants]
global $vg_offset = 0
global $vg_count = 0
global $style = 1
""", encoding="ascii")
        if toggle_pose:
            with (mod / "palette.ini").open("a") as importer:
                importer.write("""global $custom_mesh_scale = 1
global $size = 0.5
[Present]
$style = 1 - $style
$size = 1.75 - $size
[CustomShaderSkeletonMerger]
cs = null
x1 = $custom_mesh_scale
""")
        with (mod / "skin.ini").open("a") as ini:
            if raster_pose:
                with (mod / "palette.ini").open("a") as importer:
                    importer.write("global $enable_mods = 1\n")
                    if shape_keys:
                        importer.write("[CustomShaderShapeKeyApplier]\ncs = null\n")
                ini.write("""
[Constants]
global $object_detected = 0
global $mod_enabled = 1
""")
                if not hide_section and not shape_keys:
                    ini.write("""
global $step = 0
[Present]
$step = $step + 1
""")
                if hide_section:
                    ini.write(fr"""
$\Mods\harness.ini\check_textures = 0
global $show_section = 0
global $tick = 0
global $ready = 0
global $visible = 0
[Present]
$tick = $tick + 1
$show_section = $tick >= 304
if $object_detected
    $ready = 1
endif
post $object_detected = 0
[ResourceMergedSkeleton]

[CommandListCheckMaps]
CheckTextureOverride = ps-t0
CheckTextureOverride = ps-t1

[TextureOverrideCacheDiffuse]
hash = 8912f78d
match_priority = 0
{"if $object_detected" if remap else ""}
    {"if $tick < 306" if remap else ""}
    this = ResourceBand1
    {"endif" if remap else ""}
{"endif" if remap else ""}
""")
                    if short_tail:
                        ini.write("""
[ResourceEffectInput]

[CommandListSetEffect]
if ps == 27
    ps-t54 = ref ResourceEffectInput
endif
ResourceEffectInput = null
""")
                    if wide or short_tail:
                        ini.write(f"""
[TextureOverrideCacheFormat]
match_index_count = 3
match_first_index = 3
match_format = {"R32_UINT" if wide else "R8_UNORM"}
filter_index = 7

[CommandListSetMaps]
if ps-t0 == 8
    ps-t1 = ResourceBand1
elif ps-t0 == 7
    ps-t1 = ResourceBand2
endif
""")
                    if remap:
                        with (mod / "palette.ini").open("a") as importer:
                            importer.write("""
[TextureOverrideSharedMap]
hash = 8912f78d
match_priority = 1
filter_index = 4
""")
            if registration:
                with (mod / "palette.ini").open("a") as importer:
                    importer.write(f"""global $enable_mods = 1
global $mod_id = -1000
[CommandListRegisterMod]
$mod_id = {registration_result}
""")
                ini.write(r"""
[Constants]
global $object_detected = 0
global $mod_enabled = 0
global $mod_id = -1000

[Present]
if $object_detected && $mod_id == -1000
    run = CommandList\WWMIv1\RegisterMod
    $mod_id = $\WWMIv1\mod_id
    if $mod_id >= 0
        $mod_enabled = 1
    endif
endif
""")
            if check_vertex_view:
                ini.write(f"""
[ShaderOverrideCacheVertex]
hash = {fnv64((run / "cache_vs.cso").read_bytes())}
checktextureoverride = vs-t0
""")
            if shape_keys:
                # Only the second section references vertex 0 after the signed base adjustment.
                (mod / "shape_ids.buf").write_bytes(struct.pack("<3I", 29, 0, 0))
                (mod / "shape_offsets.buf").write_bytes(struct.pack("<6e", 1, 0, 0, 0, 0, 0) * 3)
                ini.write(f"""
[ShaderOverrideCacheMaterial]
hash = {fnv64((run / "cache_ps.cso").read_bytes())}
ps-t0 = ResourceBand1

[ResourceShapeKeyVertexIdBuffer]
type = Buffer
format = DXGI_FORMAT_R32_UINT
stride = 4
filename = shape_ids.buf

[ResourceShapeKeyVertexOffsetBuffer]
type = Buffer
format = DXGI_FORMAT_R16_FLOAT
stride = 2
filename = shape_offsets.buf
""")
            if remap:
                (mod / "groups.buf").write_bytes(struct.pack("<8H", 260, *([0] * 7)) * 900)
                for name, index, value in [("Forward", 0, 260), ("Reverse", 260, 0)]:
                    table = [65535] * 512
                    table[index] = value
                    (mod / f"{name}.buf").write_bytes(struct.pack("<512H", *table))
                ini.write("""
[ResourceBlendBufferOverride]
[ResourceRemappedBlendBuffer]
[ResourceBlendRemapVertexVGBuffer]
type = Buffer
format = DXGI_FORMAT_R16_UINT
filename = groups.buf
[ResourceBlendRemapForwardBuffer]
type = Buffer
format = DXGI_FORMAT_R16_UINT
filename = Forward.buf
[ResourceBlendRemapReverseBuffer]
type = Buffer
format = DXGI_FORMAT_R16_UINT
filename = Reverse.buf
""")
            if raster_pose:
                ini.write(fr"""
[TextureOverrideSecondSection]
hash = 68bc41f3
match_index_count = 3
match_first_index = 3
{"" if shape_keys else "$object_detected = 1"}
if $mod_enabled
    $\WWMIv1\vg_offset = {261 if remap or wide else 5}
    $\WWMIv1\vg_count = 1
    {"endif" if wide else ""}
    {"if ResourceMergedSkeleton !== null" if hide_section else "if $step < 0" if raster_guards else ""}
    handling = skip
""")
                if native_section:
                    ini.write("if ps-t1 == 7\ndrawindexed = 3, 9, 0\nendif\nendif\nendif\n")
                elif skip_only or hide_all:
                    ini.write("run = CommandListCheckMaps\nrun = CommandListBindMesh\nendif\nendif\n")
                else:
                    maps = ""
                    if wide:
                        maps = "run = CommandListSetMaps"
                    elif short_tail:
                        maps = "if ps-t0 == 7\nps-t1 = ResourceBand1\nelse\nps-t1 = ResourceBand2\nendif"
                    elif hide_section and not remap:
                        maps = "if ps-t1 == 7\nps-t1 = ResourceBand1\nendif"
                    ini.write(fr"""
    {"ResourceBlendBufferOverride = ref ResourceRemappedBlendBuffer" if remap else ""}
    {"ResourceEffectInput = ref ResourceBand2" if short_tail else ""}
    {"run = CommandListSetEffect" if short_tail else ""}
    {"run = CommandListCheckMaps" if hide_section else ""}
    run = CommandListBindMesh
    {maps}
    run = CommandListDrawSection
    {"endif" if hide_section or raster_guards else ""}
{"" if wide else "endif"}

[CommandListDrawSection]
    {"if $visible" if wide else "if $show_section" if hide_section else ""}
    {"drawindexed = 0, 3, 0" if remap else ""}
    {"drawindexed = 3, 9, 0" if remap else ""}
    {"run = CommandListSectionMaterial" if remap else ""}
    drawindexed = 6, {0 if shape_keys else 3}, -1
    {"endif" if hide_section else ""}
    {"if $show_section" if hide_section else ""}
    {"" if remap else f"drawindexed = {6 if short_tail else 3}, 9, 0"}
    {"endif" if hide_section else ""}
""")
                    if not hide_section and not shape_keys:
                        ini.write("if $step == 310 || $step == 312\ndrawindexed = 3, 9, 100\nendif\n")
                    if remap:
                        ini.write(f"""
[CommandListSectionMaterial]
{"" if pixel_patch else "ps-t1 = ResourceBand2"}
if $tick >= 307
    ps-t0 = ResourceBand1
elif $tick == 306
    ps-t0 = null
endif
""")
            ini.write("\n[CommandListMerge]\n")
            if toggle_pose:
                ini.write(r"""$\WWMIv1\custom_mesh_scale = $\WWMIv1\size
run = CustomShader\WWMIv1\SkeletonMerger
""")
            ini.write(fr"""
if $\WWMIv1\vg_count == 0
    $\WWMIv1\vg_offset = {260 if remap or wide else 4 if pose else 300}
    $\WWMIv1\vg_count = 1
endif

[TextureOverrideRest]
hash = {"68bc41f3" if raster_pose else "b9fef0dd"}
match_index_count = 3
match_first_index = 0
""")
            if registration or raster_pose:
                ini.write("$object_detected = 1\nif $mod_enabled\n")
            ini.write("run = CommandListMerge\n")
            if command == "private_rays":
                if pose:
                    weights = struct.pack("<H14xH14x", 260, 65535) if wide else struct.pack("<B7xB7x", 4, 255)
                    vertices = 2_120_000 if large_mesh else 900
                    if raster_pose and not hide_section and not shape_keys:
                        # The held pose gains a draw that needs the other writer's previously unused group.
                        (mod / "packed.buf").write_bytes(weights * 100 + struct.pack("<B7xB7x", 5, 255) * (vertices - 100))
                    else:
                        (mod / "packed.buf").write_bytes(weights * vertices)
                    xy = {1: (-1, -1), 31: (0, 1), 30: (1, -1), 2: (1, -1),
                          3: (-1, -1), 33: (0, 1), 32: (1, -1)} if raster_pose else {}
                    (mod / "xyz.buf").write_bytes(b"".join(
                        struct.pack("<3f", *xy.get(i, (i, 2)), -3) for i in range(900)) + bytes((vertices - 900) * 12))
                    (mod / "vectors.buf").write_bytes(bytes([127, 0, 0, 127, 0, 0, 127, 129]) * vertices)
                    for name, value in (("channels", struct.pack("<4e", 0, 1, 0.25, 0.5)), ("colors", bytes([13, 29, 37, 255]))):
                        if large_mesh:
                            data = bytearray(len(value) * vertices)
                            for i in xy:
                                data[i * len(value):(i + 1) * len(value)] = value
                        else:
                            data = value * vertices
                        (mod / f"{name}.buf").write_bytes(data)
                else:
                    (mod / "packed.buf").write_bytes(b"".join(
                        bytes([i % 64, 99, 255, 0, 0, 0, 0, 0,
                               127 if i == 1 else 0 if i == 10 else 255, 128 if i == 1 else 0]) + bytes(6)
                        for i in range(900)))
                if hide_all:
                    ini.write("""
if ResourceMergedSkeleton !== null
handling = skip
run = CommandListBindMesh
run = CommandListRestoreMesh
endif
endif

[ResourceOriginalPosition]

[CommandListRestoreMesh]
vb3 = ref ResourceOriginalPosition
""")
                else:
                    ini.write(fr"""
if $\WWMIv1\vg_count != 0
handling = skip
{"ResourceBlendBufferOverride = ref ResourceRemappedBlendBuffer" if remap else ""}
run = CommandListBindMesh
endif
{"if $mod_id >= 0" if require_mod_id else ""}
if $\WWMIv1\style == 1
drawindexed = 6, 3, -1
else
drawindexed = 9, {6 if toggle_pose else 0}, 0
endif
drawindexed = 3, 9, 0
{"endif" if require_mod_id else ""}
{"endif" if registration or raster_pose else ""}
""")
                ini.write(fr"""
[CommandListBindMesh]
{"run = CommandListSelectSection" if wide else ""}
ib = {"ResourceShortIB" if short_tail else "ResourceSkinIB"}
vb3 = {"ResourceDeformed" if shape_keys else "ResourceXYZ" if pose else "ResourceSkinPosition"}
vb5 = ResourceSkinBlend
""")
                if shape_keys:
                    ini.write("vb2 = null\n")
                if remap:
                    ini.write("""
if ResourceBlendBufferOverride === null
    vb6 = ResourcePacked
else
    vb6 = ref ResourceBlendBufferOverride
endif
""")
                else:
                    ini.write("vb6 = ResourcePacked\n")
                if pose:
                    ini.write("""
vb7 = ResourceVectors
vb8 = ResourceChannels
vb9 = ResourceColors

[ResourceVectors]
type = Buffer
stride = 8
format = DXGI_FORMAT_R8G8B8A8_SNORM
filename = vectors.buf

[ResourceChannels]
type = Buffer
stride = 8
format = DXGI_FORMAT_R16G16_FLOAT
filename = channels.buf

[ResourceColors]
type = Buffer
stride = 4
format = DXGI_FORMAT_R8G8B8A8_UNORM
filename = colors.buf
""")
                ini.write(f"""
[ResourcePacked]
type = Buffer
stride = {32 if wide else 16}
format = DXGI_FORMAT_R{16 if wide else 8}_UINT
filename = packed.buf
""")
                if pose:
                    ini.write("""
[ResourceXYZ]
type = Buffer
stride = 12
format = DXGI_FORMAT_R32G32B32_FLOAT
filename = xyz.buf
""")
            else:
                condition = "style" if command == "palette_rays" else "vg_count"
                ini.write(fr"""
handling = skip
if $\WWMIv1\{condition} == 0
drawindexed = 3, 0, 0
endif
""")
                ini.write(r"""

[TextureOverrideAmbiguous]
hash = b9fef0dd
match_priority = 1
match_index_count = 3
match_first_index = 0
if $\WWMIv1\vg_count == 0
    $\WWMIv1\vg_offset = 5
    $\WWMIv1\vg_count = 1
else
    $\WWMIv1\vg_offset = 6
    $\WWMIv1\vg_count = 1
endif
""")
            ini.write(r"""

[TextureOverrideOtherOffset]
hash = 301bdffa
match_index_count = 3
match_first_index = 3
run = CommandListMerge
handling = skip
""")
    if wide:
        with (mod / "skin.ini").open("a") as ini:
            ini.write("""
[CommandListSelectSection]
if $show_section
    $visible = $ready
else
    $visible = 0
endif
""")
    if shape_keys:
        with (mod / "skin.ini").open("a") as ini:
            ini.write(r"""
[ResourceDeformed]

[ResourceOutput]
type = RWBuffer
format = R32_FLOAT
stride = 12

[CommandListApply]
cs-t2 = ResourceXYZ
cs-u1 = ResourceOutput
run = CustomShader\WWMIv1\ShapeKeyApplier
ResourceDeformed = copy ResourceOutput
""")
    if pixel_patch:
        with (mod / "palette.ini").open("a") as importer:
            importer.write(r"""
[ResourceEffect]
filename = band2.dds

[ShaderRegexCacheEffect]
shader_model = ps_6_0
dx12_match_registers = t0 t1
ps-t1 = ResourceEffect

[ShaderRegexCacheEffect.InsertDeclarations]
dcl_resource_texture1d (float,float,float,float) t120

[ShaderRegexCacheEffect.DxilPatternA]
(?s)\A(?=.*define void @CachePixel\(\)).*?\K(?<head>  call void @dx\.op\.storeOutput\.f32\(i32 5, i32 0, i32 0, i8 1, float )%\d+(?<tail>\).*?\n)

[ShaderRegexCacheEffect.DxilPatternA.Replace]
%zz_tint = call %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32 66, %dx.types.Handle %zz_d3dmigoto_t120, i32 0, i32 172, i32 undef, i32 undef, i32 undef, i32 undef, i32 undef)\n
%zz_green = extractvalue %dx.types.ResRet.f32 %zz_tint, 0\n
${head}%zz_green${tail}

[ShaderRegexCacheEffect.DxilPatternB]
(?<declaration>declare %dx\.types\.Handle @dx\.op\.createHandle\([^\n]+\n)

[ShaderRegexCacheEffect.DxilPatternB.Replace]
declare %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i32) #2\n
${declaration}

[Present]
x172 = 1
""")
    if command == "palette_rays":
        with (mod / "skin.ini").open("a") as ini:
            ini.write(r"""
[ShaderRegexRayMaterial]
shader_model = ps_6_0
dx12_match_registers = t0

[ShaderRegexRayMaterial.DxilPattern]
(?<head>  call void @dx\.op\.storeOutput\.f32\(i32 5, i32 0, i32 0, i8 0, float )(?<value>%\d+)(?<tail>\).*?\n)

[ShaderRegexRayMaterial.DxilPattern.Replace]
%zz_red = fmul float ${value}, 5.000000e-01\n
${head}%zz_red${tail}
""")
    split = command in ("private_rays", "palette_rays")
    animated = split or mode == 77
    args = (f"frames={max(3, frames)}", "registration") if registration else (f"frames={frames}", *(probe or (command,)))
    if registration and "--automatic" in sys.argv:
        args += ("warmup_rays",)
    if delayed_presents:
        # Keep the draw count above the frame generation threshold after the ray replays.
        args = ("frames=4", "registration", "others=8", f"delayed_presents={delayed_presents}")
    if short_indices:
        args += ("short_indices",)
    if raster_pose:
        args = ("frames=310" if shape_keys or hide_section or remap or raster_guards else "frames=604", "raster_pose")
        if "--automatic" in sys.argv:
            args = ("frames=460", "raster_pose", "pause_rays")
        if raster_guards:
            args += ("raster_guards",)
    if toggle_pose:
        # The initial frame warms up skinning. Sample both sides of the switch at frames 300 and 301.
        args = ("frames=301", command, "toggle_pose")
    if search_hits:
        args += ("search_hits",)
    if alias_texture:
        args += ("alias_texture",)
    if written_deltas:
        args += ("written_deltas",)
        (mod / "deltas.hlsl").write_text("""RWBuffer<float> deltas : register(u3);
[numthreads(1,1,1)]
void main() { deltas[6] = 0.125; deltas[10] = 1.0; }
""")
        with (mod / "skin.ini").open("a") as ini:
            ini.write(f"""
[ShaderOverrideDeform]
hash = {fnv64((run / "positions.cso").read_bytes())}
checktextureoverride = cs-u3

[TextureOverrideDeltas]
hash = 9374ce84
override_byte_stride = 24
override_vertex_count = 900
handling = skip
run = CustomShaderDeform

[CustomShaderDeform]
cs = deltas.hlsl
dispatch = 1, 1, 1
""")
    result = subprocess.run([run / "skin.exe", *args], cwd=run, text=True, stdout=subprocess.PIPE)
    picture = result.stdout
    print(picture, flush=True)
    result.check_returncode()
    if raster_pose:
        samples = [s.split() for s in picture.splitlines() if s.startswith("cache triangles:")]
        if shape_keys:
            native_color, mod_color = (0, 0, 255), (37, 29, 13)
        else:
            native_color, mod_color = (255, 0, 0), (13, 29, 37)
        native = (2, native_color, native_color)
        expected_frames = [native] * (10 if shape_keys or hide_section or remap or raster_guards else 304)
        if "--raster" in sys.argv:
            both = (6, mod_color, mod_color)
            expected_frames = [both] * len(expected_frames)
            if hide_section:
                expected_frames[:5] = [(3, mod_color, (0, 0, 0))] * 5
                effect = 255 if wide or short_tail or (remap and not pixel_patch) else 13
                expected_frames[5:] = [(6, mod_color, (37, 29, effect))] * 5
                if remap:
                    expected_frames[7] = (6, mod_color, (91, 29, effect))
                expected_frames[8] = (6, mod_color, (37, 29, 13))
            # The indirect writer overwrites current positions on 306. On 307 only history is lost.
            if skip_only:
                expected_frames = [(3, mod_color, (0, 0, 0))] * len(expected_frames)
            if hide_all:
                expected_frames = [(0, (0, 0, 0), (0, 0, 0))] * len(expected_frames)
            if native_section or raster_guards:
                expected_frames = [(4, mod_color, native_color)] * len(expected_frames)
            if len(expected_frames) > 15:
                expected_frames[12] = expected_frames[14] = (7, mod_color, mod_color)
            if raster_guards:
                # A UAV clear invalidates the pose. A preceding list leaves the IB in INDEX_BUFFER only.
                expected_frames[3] = expected_frames[5] = native
            expected_frames[6] = native
            if "--automatic" in sys.argv:
                # The first submission after startup or a long DXR pause uses native geometry.
                expected_frames[0] = expected_frames[4] = native
        patched = False
        for frame, (sample, target) in enumerate(zip(samples, expected_frames, strict=True), 300):
            actual = (int(sample[2]), tuple(map(int, sample[4:7])), tuple(map(int, sample[7:])))
            # ShaderRegex can finish after the first draw. Once applied, the tint
            # must survive both the private draw and the guarded native fallback.
            if pixel_patch and (patched or actual[1][1] == 255):
                patched = True
                count, left, right = target
                target = (count, (left[0], 255, 255), (right[0], 255, 255) if count != 3 else right)
            if "--automatic" in sys.argv and frame >= 304:
                frame += 150
            assert actual == target, (frame, actual, target)
        if pixel_patch:
            assert patched, samples
    if probe:
        original = "0 0" if "late_scene" in probe else "1 0"
        redirected = "--visibility" in sys.argv and not {
            "partial_blas", "late_scene", "share_after_close", "overwrite_part", "indirect_overwrite"}.intersection(probe)
        if mode == 77:
            assert f"visibility moved bar: {int(redirected)} 0" in picture, picture
        if "trace_surface" in probe:
            surface = "0 2 1 3" if redirected and "--materials" in sys.argv else "1 0 1 0"
            assert f"indirect surface: {surface}, inline: {int(not redirected)}" in picture, picture
            if "dual_blas" in probe:
                assert "second surface: 3" in picture, picture
        if "trace_parts" in probe:
            if "split_blas" in probe:
                # The cell is a separate single-geometry BLAS. The bar has no
                # compatible hit records, so indirect rays keep the native square.
                visible = int(not (redirected and "--materials" in sys.argv))
                assert picture.splitlines().count(f"second cell: {visible}") == 2, picture
            replaced = redirected and "--materials" in sys.argv and "split_blas" not in probe
            square = 1286 if replaced and mode == 75 else 286
            cell = int("split_blas" not in probe and (not replaced or "native_parts" in probe))
            assert f"indirect primitives: {square} {cell} 286 0, inline: {int(not redirected)}" in picture, picture
            parts = f"0 {2 * cell} 1 {int(animated)}" if replaced else f"1 {2 * cell} 1 0"
            assert f"indirect parts: {parts}, inline: {int(not redirected)}" in picture, picture
        hits = ("0 0" if animated else "0 1") if redirected else original
        translated = "1 1" if "multiple_rows" in probe else "0 0"
        expected_hits = f"visibility square/bar: {hits} then {original}, translated square: {translated}"
        if "repeat_scene" in probe:
            assert [line for line in picture.splitlines() if line.startswith("visibility square/bar:")] == [
                expected_hits, "visibility square/bar: 0 0 then 0 0, translated square: 0 0", expected_hits], picture
        else:
            assert expected_hits in picture, picture
        if "visibility_table" in probe:
            left = "0" if "late_scene" in probe else "1"
            first_cell = "0" if redirected and "native_parts" not in probe else left
            assert f"visibility left cell: {first_cell} {left}" in picture, picture
    assert expected in next(line for line in picture.splitlines() if "mod bar where it is in its file" in line)
    assert ("DRAWN" if animated else "empty") in next(
        line for line in picture.splitlines() if "mod bar where its compute shader moves it" in line)
    if split:
        registered = (registration and "--registration" in sys.argv and registration_result >= 0
                      and not short_indices and delayed_presents <= 2)
        assert ("empty" if registered else "DRAWN") in next(
            line for line in picture.splitlines() if "animated bar lower band" in line)
        if command == "palette_rays":
            assert "(115,153,51)" in next(line for line in picture.splitlines() if "animated bar lower band" in line)
        assert "empty" in next(line for line in picture.splitlines() if "animated bar between bands" in line)
    square = "DRAWN" if mode in (68, 69) else "empty"
    assert square in next(line for line in picture.splitlines() if "game square" in line)
    errors = [line for line in (run / "d3d11_log.txt").read_bytes().splitlines() if b"debug layer error" in line]
    assert not errors, errors
    if "--runtime" in sys.argv:
        return []
    return [json.loads(line) for line in trace.read_text(encoding="utf-8").splitlines()]


def check_skipped_blas():
    mod.mkdir(parents=True, exist_ok=True)
    (mod / "skin.ini").write_text("[TextureOverrideSkip]\nhash = 52a140fd\nhandling = skip\n", encoding="ascii")
    for shared in (False, True):
        args = ["frames=5", "visibility_rays", "visibility_table", "split_visibility", "multiple_rows"]
        if shared:
            args.append("share_after_close")
        picture = subprocess.check_output([run / "skin.exe", *args], cwd=run, text=True)
        # The translated instance uses a different BLAS built from the same
        # streams, unless the upload was changed to share the target address.
        visible = int(shared or "--visibility" not in sys.argv)
        assert f"visibility square/bar: {visible} 0 then 1 0, translated square: 1 1" in picture, picture
        assert "empty" in next(line for line in picture.splitlines() if "game square" in line), picture
        assert b"debug layer error" not in (run / "d3d11_log.txt").read_bytes()


def check_skin_cache_skip():
    subprocess.run([sys.executable, here / "make_mod.py", mod, "67"], check=True)
    for source in ("68bc41f3", "e1596ed4"):
        (mod / "skin.ini").write_text(f"[TextureOverrideRest]\nhash = {source}\nhandling = skip\n", encoding="ascii")
        picture = subprocess.check_output([run / "skin.exe", "frames=322", "raster_pose", "raster_guards"], cwd=run, text=True)
        triangles = [int(line.split()[2]) for line in picture.splitlines() if line.startswith("cache triangles:")]
        # The cache VS survives Present at frame 308, allowing ShaderRegex to link.
        # A preceding list overwrites the pose at 315 and its source at 321. A UAV clear at 317
        # and misaligned sections at 318 and 319 (after Close) must also draw.
        assert triangles[9] == 0 and triangles[11:] == [0, 0, 0, 0, 2, 0, 2, 2, 2, 0, 2], (source, triangles)
        assert b"debug layer error" not in (run / "d3d11_log.txt").read_bytes()


def check_mixed_masks():
    capture(70, "DRAWN", probe=("visibility_rays", "visibility_table", "split_visibility", "joined_parts",
                                "multiple_rows", "split_blas", "trace_parts"))


if "--runtime" in sys.argv:
    outputs = (trace, run / "dx12_raster.jsonl", run / "dx12_diagnostics")
    before = [p.stat().st_mtime_ns if p.exists() else None for p in outputs]
    check_skipped_blas()
    check_skin_cache_skip()
    check_mixed_masks()
    capture(77, "empty", probe=("visibility_rays", "multiple_rows"), frames=5)
    capture(73, "empty", "palette_rays", probe=("palette_rays", "visibility_rays", "visibility_table",
                                               "split_visibility", "joined_parts", "multiple_rows", "trace_surface"), frames=5)
    capture(67, "empty", "private_rays", pose=True, raster_pose=True, raster_guards=True)
    capture(67, "empty", "private_rays", pose=True, raster_pose=True, hide_section=True, short_tail=True)
    capture(71, "empty", "private_rays", pose=True, frames=6)
    for path, timestamp in zip(outputs, before, strict=True):
        assert (path.stat().st_mtime_ns if path.exists() else None) == timestamp, path
    print("DXR runtime without trace files or screenshots OK")
    sys.exit(0)


check_skipped_blas()
check_skin_cache_skip()
check_mixed_masks()
for options in [(), ("partial_blas",), ("visibility_table", "rs11"), ("visibility_table",),
                ("visibility_table", "late_scene"), ("visibility_table", "indirect_visibility"),
                ("visibility_table", "indirect_visibility", "late_scene"), ("multiple_rows",),
                ("multiple_rows", "share_after_close"), ("visibility_table", "split_visibility"),
                ("visibility_table", "split_visibility", "partial_blas"),
                ("visibility_table", "split_visibility", "indirect_overwrite"),
                ("visibility_table", "split_visibility", "indirect_unused"),
                ("visibility_table", "split_visibility", "late_scene"),
                ("visibility_table", "split_visibility", "joined_parts", "multiple_rows"),
                ("visibility_table", "split_visibility", "joined_parts", "native_parts", "second"),
                ("visibility_table", "split_visibility", "joined_parts", "native_parts", "second", "separate_build"),
                ("visibility_table", "split_visibility", "native_parts", "second"),
                ("visibility_table", "split_visibility", "native_parts", "second", "overwrite_part"),
                ("visibility_table", "split_visibility", "native_parts", "second", "barrier_prefix", "overwrite_part"),
                ("visibility_table", "split_visibility", "native_parts", "indirect_visibility", "barrier_prefix"),
                ("visibility_table", "split_visibility", "multiple_rows", "native_parts", "indirect_visibility")]:
    events = capture(70 if "joined_parts" in options else 0, "DRAWN", probe=("visibility_rays", *options))
    if "separate_build" in options:
        cells = {(e["record"], e["ordinal"]) for e in events if e["type"] == "indices" and e["width"] == 2}
        bounds = [e["bounds"] for e in events if "bounds" in e and (e["record"], e["ordinal"]) in cells]
        assert bounds == [[140, 161], [140, 161]], bounds
    first, second = [e for e in events if "inline_queries" in e]
    assert (first["type"] == "indirect") == ("indirect_visibility" in options)
    if "visibility_table" in options:
        query, = first["inline_queries"]["cs"]
        assert (query["mask"], query["constant_flags"]) == (4, 557 if "indirect_visibility" in options else 541)
    binding = "as" if "visibility_table" in options else "roots"
    assert first[binding] == second[binding]
    if "visibility_table" in options and "rs11" not in options:
        samples = [e for e in events if "submitted_as" in e]
        assert len(samples) == 2
        assert samples[0]["submitted_as"] == samples[1]["submitted_as"]
        assert (samples[0]["submitted_as"][0]["address"] != first["as"][0]["address"]) == ("late_scene" in options)
        if "--visibility" in sys.argv:
            assert ("pending_visibility_source" if "split_visibility" in options else "pending_visibility_tlas") in first
    report = analyze_events(events)
    routes = report["visibility_bindings"]
    if "barrier_prefix" in options:
        profile, = report["inline_profiles"]
        prefix = "other_commands" if "overwrite_part" in options else "barriers_only"
        assert profile["submission_prefix"] == {prefix: 2}, profile
    if "--visibility" not in sys.argv:
        assert not routes
    elif "split_visibility" in options:
        if {"late_scene", "partial_blas", "overwrite_part", "indirect_overwrite"}.intersection(options):
            assert routes == {"native_at_submission": 1}
        else:
            assert routes == {"private_across_lists": 1}
            if "joined_parts" in options or "native_parts" in options:
                if "joined_parts" in options:
                    slots = (0, 1, 3) if "native_parts" in options else (0, 3)
                    modified = (0, 3)
                else:
                    slots, modified = range(4), (0,)
                assert samples[0]["visibility_parts"] == [{"slot": i, "mod": i in modified} for i in slots]
                assert samples[0].get("visibility_layout") == [4], samples[0]
    elif "partial_blas" in options:
        assert not routes
    elif "late_scene" in options:
        assert routes == {"native_at_submission": 1}
    elif "visibility_table" in options and "rs11" not in options:
        assert routes == {"private_at_submission": 1}
    else:
        assert routes == {"private_at_recording": 1}

# Frame 4 is outside the trace window. Both dispatch types must still see the selected geometry.
for options in [("repeat_scene",), ("indirect_visibility", "barrier_prefix"), ("indirect_overwrite",)]:
    capture(70, "DRAWN", frames=5, probe=("visibility_rays", "visibility_table", "split_visibility",
                                          "joined_parts", "native_parts", "second", "separate_build", *options))

repeated = capture(70, "DRAWN", probe=("visibility_rays", "visibility_table", "split_visibility", "joined_parts",
                                       "native_parts", "second", "repeat_scene"))
if "--visibility" in sys.argv:
    direct, indirect, moved = [e for e in repeated if "private_visibility_tlas" in e]
    assert indirect["visibility_bytes"] == 0 and indirect["private_visibility_tlas"] == direct["private_visibility_tlas"]
    assert moved["visibility_parts"] == direct["visibility_parts"]

for mode in (68, 69):
    fallback = capture(mode, "empty")
    emitted = [(e["type"], e.get("count"), e.get("start")) for e in fallback
               if e["type"] in ("mod", "native", "unsupported_draw", "skipped_draw")]
    assert emitted == [("native", e["count"], e["start"]) for e in fallback if e["type"] == "draw"], emitted

skipped = analyze_events(capture(66, "empty"))
assert skipped["mesh_candidates"] == {"skipped_draw": 2, "shared_blas": 1}, skipped["mesh_candidates"]
assert not skipped["mesh_builds"]
shared = capture(72, "empty", "palette_rays", probe=("palette_rays", "visibility_rays", "visibility_table",
                                                    "split_visibility", "joined_parts"))
assert len([e for e in shared if e["type"] == "mesh_build"]) == 1
draws = [e["textures"] for e in shared if e["type"] == "mod"]
sources = sorted(t["original"] for t in draws[0])
assert [e["material_sources"] for e in shared if "material_sources" in e] == [sources, sources]
if "--visibility" in sys.argv:
    parts, = [e["visibility_parts"] for e in shared if "visibility_parts" in e]
    expected = [{str(t["original"]): [t["replacement"], u["replacement"]]
                 for t, u in zip(first, second, strict=True)} for first, second in (draws[:2], draws[2:])]
    assert expected[0] != expected[1]
    assert [(p["slot"], p.get("materials")) for p in parts] == [(0, expected[0]), (3, expected[1])], parts

material_scene = ("palette_rays", "visibility_rays", "visibility_table", "split_visibility", "joined_parts", "multiple_rows")
parts_scene = (*material_scene, "trace_parts")
if "--materials" in sys.argv:
    capture(75, "empty", "palette_rays", probe=("palette_rays", "visibility_rays", "visibility_table",
                                              "split_visibility", "native_parts", "multiple_rows", "trace_parts"))
    surfaces = capture(73, "empty", "palette_rays", probe=(*material_scene, "trace_surface"))
    capture(73, "empty", "palette_rays", probe=(*material_scene, "trace_surface", "split_blas"))
    dual = capture(73, "empty", "palette_rays", probe=(*material_scene, "trace_surface", "dual_blas"))
    dual_scene, = (event["ray_scene_candidate"] for event in dual if "ray_scene_candidate" in event)
    assert dual_scene["hit_geometry"] and dual_scene["private"] == dual_scene["hit_scene"], dual_scene
    capture(73, "empty", "palette_rays", probe=(*material_scene, "trace_surface", "auxiliary"))
    capture(73, "empty", "palette_rays", probe=(*material_scene, "trace_surface", "separate_build"))
    surface_report = analyze_events(surfaces)
    assert surface_report["hit_scene_proposals"] == {"draw_geometry": 1}
    assert surface_report["guard_selections"]["dispatch"] == {"private": 1}
    capture(73, "empty", "palette_rays", probe=(*parts_scene, "trace_surface"), frames=5)
    shared_surface = capture(73, "empty", "palette_rays", probe=(*material_scene, "trace_surface", "share_after_close"))
    assert analyze_events(shared_surface)["guard_selections"]["dispatch"] == {"native": 1}
    uniform = capture(75, "empty", "palette_rays", probe=parts_scene)
    proposals = analyze_events(uniform)["hit_scene_proposals"]
    assert proposals == {"mod_geometry": 1, "mod_textures": 1}, proposals
    capture(75, "empty", "palette_rays", probe=parts_scene, frames=5)
    capture(75, "empty", "palette_rays", probe=(*parts_scene, "share_after_close"))
    capture(74, "DRAWN", probe=("visibility_rays", "visibility_table", "split_visibility", "joined_parts",
                                "multiple_rows", "trace_parts"))
traced_parts = capture(73, "empty", "palette_rays", probe=parts_scene)
if "--materials" in sys.argv:
    proposals = analyze_events(traced_parts)["hit_scene_proposals"]
    assert proposals == {"mod_geometry": 1, "hidden_only": 1}, proposals
    shared = capture(73, "empty", "palette_rays", probe=(*parts_scene, "share_after_close"))
    assert not analyze_events(shared)["hit_scene_proposals"]
    capture(73, "empty", "palette_rays", probe=parts_scene, frames=5)
computed = capture(73, "empty", "palette_rays", probe=material_scene)
bands = [{t["slot"]: t for t in e["textures"]} for e in computed if e["type"] == "mod"]
upper, lower = bands
assert upper[0]["replacement"] != lower[0]["replacement"]
assert [e["material_sources"] for e in computed if "material_sources" in e] == [
    sorted(t["original"] for t in upper.values())]
probes = analyze_events(computed)["material_probes"]
if "--materials" in sys.argv:
    assert len(probes) == 4, probes
    maps = {(p["source"], p["channel"]): p for p in probes}
    for slot in (0, 1):
        for channel, x in enumerate((1, 125)):
            probe = maps[upper[slot]["original"], channel]
            assert probe["slot"] == 0 and probe["integer"]
            for i, (hit, band, primitive, y) in enumerate(zip(probe["runs"], bands, (0, 1102), (45, 1), strict=True)):
                expected = 0x800000 | (1 ^ i ^ slot) << 16 | y << 8 | x
                assert hit == dict(primitive=primitive, replacement=band[slot]["replacement"], status="hit",
                                   texel=[x, y], words=[expected, 0, 0, 0]), hit
    ambiguous = capture(73, "empty", "palette_rays", probe=(*material_scene, "share_after_close"))
    rejected = analyze_events(ambiguous)["material_probes"]
    assert len(rejected) == 4
    for batch in rejected:
        assert [(run["status"], run.get("words")) for run in batch["runs"]] == [("instance", None)] * 2
else:
    assert not probes

searched = capture(67, "empty", "palette_rays", search_hits=True)
native_scene, mod_scene, material_scene_address = [event["dst"] for event in searched if event["type"] == "tlas"]
# The three guarded dispatches expose the selected argument on every replay.
guard_scenes = [(native_scene, native_scene)] * 2 + [
    (material_scene_address, material_scene_address), (material_scene_address, native_scene)
] + [(native_scene, native_scene)] * 3
assert [event["raygen_scene"]["address"] for event in searched if "raygen_scene" in event] == [
    address for direct, indirect in guard_scenes
    for address in (mod_scene, native_scene, mod_scene, direct, indirect, native_scene)]
submitted = [e for e in searched if "submitted_raygen" in e]
assert len(submitted) == 7 and all(e["submitted_raygen"]["address"] == mod_scene for e in submitted)
streams = {(p["consumer"][0], s.get("register")) for p in analyze_events(searched)["candidates"]
           for t in p["trace_records"] for s in t["selectors"] if s.get("element") == 3}
assert streams == {(e["order"], r) for e, r in zip(submitted, [11, 11, 11, None, 12])}, streams
base = submitted[0]["submitted_raygen"]["record"]
assert [e["submitted_raygen"]["record"] - base for e in submitted] == [0, 0, 128, 128, 0, 0, 0]
assert [e["ray_upload_match"] for e in searched if "ray_upload_match" in e] == [True] * 7
moved_scene = analyze_events(
    dict(e, raygen_scene=dict(e["raygen_scene"], address=native_scene))
    if e.get("raygen_scene", {}).get("address") == mod_scene else e for e in searched)
assert moved_scene["reasons"].get("raygen_scene_mismatch") == 14, moved_scene["reasons"]
assert moved_scene["ray_uploads"] == {"mismatch": 7}, moved_scene["ray_uploads"]
late_alias = capture(67, "empty", "palette_rays", alias_texture=True)
detail = next(t["original"] for e in late_alias if e["type"] == "mod" for t in e["textures"] if t["slot"] == 1)
assert [e["material_sources"] for e in late_alias if "material_sources" in e] == [[detail]]
assert analyze_events(late_alias)["material_joins"] == {"ambiguous": 8, "unique": 8}

palette = capture(67, "empty", "palette_rays")
cache_draw, = [e for e in palette if e.get("raster_inputs", {}).get("palette_ranges")]
assert cache_draw["raster_inputs"]["palette_ranges"][0].get("projected_draws") == []
assert cache_draw["raster_inputs"].get("vertex_fetch") == dict(
    xyz=9, pair=7, cb=2, word=3, channels=8, width_word=1, channel_mask=9, masked=6, mask_word=0), cache_draw
assert cache_draw["raster_inputs"].get("vertex_table") == dict(
    parameter=3, count=7, xyz=1, vectors=4, channels=0, colors=6), cache_draw
views = [e["vertex_views"] for e in palette if "vertex_views" in e]
fetches, guarded = views[:-55], views[-55:]
restored, first = guarded[:2]
reverse, missing, partial = guarded[12], guarded[23], guarded[34]
for i, private in enumerate((first, reverse, missing, partial, first)):
    assert guarded[11*i:11*(i+1)] == [restored, private, restored, restored, private] * 2 + [restored]
# The private CB lives on the GPU. PaletteProbe verifies both layouts in the VS output.
assert (restored["first"], restored["width"], restored["index_mask"]) == (1, 1, 0)
assert first["xyz"]["resource"] == restored["pair"]["resource"]
assert first["pair"]["resource"] == restored["xyz"]["resource"]
assert reverse["xyz"]["resource"] == first["pair"]["resource"]
assert reverse["pair"]["resource"] == first["xyz"]["resource"]
assert missing == {k: first[k] for k in ("channels", "masked")}
assert [(v["pair"]["first"], v["channels"]["first"], v["width"]) for v in fetches] == [
    (112, 80, 2), (112, 80, 2), (112, 80, 2), (112, 86, 4), (114, 80, 4), (112, 80, 4)], fetches
assert [e["cache_views_unchanged"] for e in palette if "cache_views_unchanged" in e] == [True] * 6 + [False] * 6
assert ["palette_words" in e for e in palette if "cache_views_unchanged" in e] == [True] * 6 + [False] * 6
submitted = [e.get("submitted_window") for e in palette if "cache_views_unchanged" in e]
assert submitted[0:6:2] == [
    dict(positions=[16, 24], output=[12, 24], blends=[160, 32], palette=[112, 48],
         extra=[offset, 48], vector_input=[448, 16], vector_output=[16, 32])
    for offset in (344, 344, 320)], submitted
assert submitted[1:6:2] == [dict(positions=[40, 12], output=[36, 12], blends=[192, 16], palette=[112, 48],
                                extra=[392, 24], vector_input=[464, 8], vector_output=[48, 16])] * 3
assert submitted[6:] == [None] * 6
zero = dict(active=0, position=0, normal=0)
normal = dict(active=1, position=0, normal=1)
both = dict(active=1, position=1, normal=1)
deformations = [e.get("deformation") for e in palette if "cache_views_unchanged" in e]
assert deformations == [zero, normal, both, normal, zero, normal] + [None] * 6, deformations
palette_report = analyze_events(palette)
assert palette_report["position_windows"]["cache_status"] == {"verified_views": 6, "changed_views": 6}
assert palette_report["position_windows"]["deformations"] == {"active": 4, "zero": 2}
table_reads = [p["trace_records"][0] for p in palette_report["candidates"] if p["raygen"] == "Trace"]
assert [r["selectors"][0].get("register") for r in table_reads] == [11] * 4 + [12] * 6, [r["selectors"] for r in table_reads]
rotated = deepcopy(palette)
for heap in (e for e in rotated if "hit_buffers" in e):
    for view in heap["hit_buffers"]:
        if view[0] == 26:
            view[1] += 1
uncertain = [p["trace_records"][0] for p in analyze_events(rotated)["candidates"] if p["raygen"] == "Trace"]
assert [[b["register"] for b in r["buffers"] if b.get("candidate_reads")] for r in uncertain] == [[11, 12]] * 10
original, detail = [t["resource"] for t in table_reads[0]["textures"]]
bands = [e for e in palette if e["type"] == "mod"]
assert [[t["original"] for t in e.get("textures", [])] for e in bands] == [[original, detail]] * 2, bands
replacements = [e["textures"][0]["replacement"] for e in bands]
assert len(set(replacements)) == 2
assert [e["textures"][1]["replacement"] for e in bands] == replacements[::-1]
assert bands[0]["attributes"] == bands[1]["attributes"]
uv, mirrored = bands[0]["attributes"]
assert uv["buffer_bytes"] == mirrored["buffer_bytes"] == (mod / "uv.buf").stat().st_size
consumers = [c for g in palette_report["skinned_geometry"] for c in g["consumers"]]
coordinates = [c.get("hit_coordinates") for c in consumers if any(r.get("textures") for r in c["trace_records"])]
uv_words = palette_report["mesh_results"][0]["vertices"] * 24 // 4
assert coordinates == [[dict(index=0, format=34, stride=24, offset=4, address=uv["address"], first_dword=0, dwords=uv_words),
                        dict(index=1, format=16, stride=24, offset=8, address=mirrored["address"], first_dword=0, dwords=uv_words)]] * 8, coordinates
assert all("hit_coordinates" not in c for c in consumers if c["mesh"] == "shared_blas")
view = dict(format=42, mip=0, mips=1, clamp=0, mapping=5768)
texture = dict(space=0, register=9, resource=original, dimension=4, **view, candidate_reads={"closest": [3]})
secondary = dict(space=0, register=14, resource=detail, dimension=4, **view, candidate_reads={"closest": [4]})
assert [r.get("textures") for r in table_reads] == [[texture, secondary]] * 4 + [[]] * 6
resolved = [t for c in consumers for record in c["trace_records"] for t in record.get("textures", [])]
runs = [dict(first=first, slot=0, replacement=draw["textures"][0]["replacement"], attribute_slots=[1])
        for draw, first in zip(bands, (0, bands[0]["count"] // 3))]
depth = [dict(draw, color_targets=0, textures=[]) for draw in bands]
native, = [e["native_textures"] for e in palette if "native_textures" in e]
submitted_bands = [dict(bands[0], native_textures=native), bands[1]]
source = dict(slot=0, **view, unchanged=True)
assert material_candidate([depth, submitted_bands, depth], texture) == dict(status="unique", runs=runs, sources=[[source]])
missing = [dict(draw, textures=[]) for draw in bands]
assert material_candidate([bands, missing], texture) == dict(status="conflicting_passes", sources=[None, None])
detail_runs = [dict(run, slot=1, replacement=value) for run, value in zip(runs, reversed(replacements), strict=True)]
assert resolved == [
    dict(texture, raster=dict(status="unique", runs=runs, prepared=True, sources=[[source]])),
    dict(secondary, raster=dict(status="unique", runs=detail_runs, prepared=True, sources=[[dict(source, slot=1)]])),
] * 8, resolved
different_mip = deepcopy(palette)
for heap in different_mip:
    for descriptor in heap.get("hit_textures", ()):
        if descriptor[1] == detail:
            descriptor[4] += 1
assert analyze_events(different_mip)["material_joins"] == {"unique": 8, "incompatible_view": 8}
unmodified = analyze_events(dict(e, textures=[]) if e["type"] == "mod" else e for e in palette)
assert unmodified["material_joins"] == {"no_override": 16}, unmodified["material_joins"]
incomplete = analyze_events(e for e in palette if "native_textures" not in e)
assert incomplete["material_joins"] == {"unverified_slot": 16}, incomplete["material_joins"]
aliased = analyze_events(dict(e, native_textures=native + [dict(native[0], slot=2)]) if "native_textures" in e else e
                         for e in palette)
assert aliased["material_joins"] == {"ambiguous": 8, "unique": 8}, aliased["material_joins"]
conflicting = dict(bands[0]["textures"][0], slot=1, replacement=bands[1]["textures"][0]["replacement"])
other_slot = dict(bands[1], textures=[conflicting])
assert material_candidate([[bands[0], other_slot]], texture) == dict(status="inconsistent_slot", sources=[None])
array_view = dict(bands[0], textures=[dict(bands[0]["textures"][0], dimension=5)])
assert material_candidate([[array_view, bands[1]]], texture) == dict(status="unsupported_view", sources=[None])
ambiguous = analyze_events(dict(e, textures=e["textures"] + [conflicting]) if e is bands[0] else e for e in palette)
assert ambiguous["material_joins"] == {"ambiguous": 8, "unique": 8}, ambiguous["material_joins"]
# Replay a table-backed raw attribute read with a rotating buffer and a short view.
raw = deepcopy(palette)
draw = next(e for e in raw if e["type"] == "draw" and e["record"] == bands[0]["record"])
for i, heap in enumerate(e for e in raw if "hit_buffers" in e):
    for view in heap["hit_buffers"]:
        if view[0] in (20, 21):
            view[1:] = [draw["ib_id"] if i == 2 else draw["vb_id"], 0, draw["vb_bytes"] // 4 - (i == 3), 39]
reads = [view.get("raster_inputs") for g in analyze_events(raw)["skinned_geometry"] for c in g["consumers"]
         for record in c["trace_records"] for view in record["buffers"] if view.get("candidate_reads") and view["space"] == 3]
layout = [dict(slot=0, semantic=name, index=0, format=fmt, offset=offset, stride=40)
          for name, fmt, offset in (("POSITION", 6, 0), ("SOURCE", 41, 12))]
assert reads == [layout] * 4 + [None] * 10 + [layout] * 8, reads
overflow = analyze_events(dict(e, cb_words=[1, 8, 2, 2, 16, 4]) if e.get("cb_words") == [1, 8, 2, 2, 16, 3]
                          else e for e in palette)
assert overflow["position_windows"]["cache_status"]["invalid_window"] == 3
changed = analyze_events(dict(e, cb_words=[1, 8, 2, 2, 16, 2]) if e.get("cb_words") == [1, 8, 2, 2, 16, 3]
                         else e for e in palette)
assert changed["position_windows"]["cache_status"]["changed_window"] == 3
writer = next(e for e in palette if "skin_cache" in e and e["groups"] == [1, 1, 1])
window = cache_window(writer, [1, 8, 2, 2, 16, 3], writer["skin_cache"])
assert window["vector_input"][1:] == (464, 8)
assert window["vector_output"][1:] == (48, 16)
for role in ("vector_input", "vector_output"):
    short = dict(writer, views=[dict(view, elements=5) if view["resource"] == window[role][0]
                                and view["reg"] == writer["skin_cache"][role] else view for view in writer["views"]])
    assert cache_window(short, [1, 8, 2, 2, 16, 3], writer["skin_cache"]) is None
animated = capture(67, "empty", "private_rays")
emitted = [event for event in animated if event["type"] == "mod"]
assert all(event["format"] == 57 for event in emitted)
assert [(e["count"], e["instances"], e["start"], e["base"], e["first_instance"]) for e in emitted] == list(
    struct.iter_unpack("<IIIiI", (mod / "draws.buf").read_bytes()))
rows = [event["rows"] for event in animated if "rows" in event]
assert len(rows) == 8
for replay, (native, private) in enumerate(zip(rows[::2], rows[1::2])):
    assert native[1] == private[1] and native[0][1:] == private[0][1:]
    assert (native[0][0] != private[0][0]) == (replay in (0, 2))
    assert native[2][1:] == private[2][1:]
    assert private[2][0] == (private[0][0] if replay == 2 else native[2][0])
split = analyze_events(animated)
fields = [p["trace_records"][0]["selectors"][0] for p in split["candidates"] if p["raygen"] == "Trace"]
assert [s.get("register") for s in fields] == [11, 11] + [12] * 6, fields
unobserved = analyze_events(dict(e, submitted_selector_words=[]) if "submitted_selector_words" in e else e for e in animated)
stale = [p["trace_records"][0]["selectors"][0] for p in unobserved["candidates"] if p["raygen"] == "Trace"]
assert [s.get("register") for s in stale] == [11, 11] + [None] * 6, stale
assert split["material_joins"] == {"changed_view": 2, "missing": 4}, split["material_joins"]
native, = [e["native_textures"] for e in animated if "native_textures" in e]
assert {t["slot"] for t in native if t["resource"] == emitted[0]["textures"][1]["original"]} == {1, 2}
assert [e["material_sources"] for e in animated if "material_sources" in e] == [[]]
plans = split["position_windows"]["skin_plans"]
assert plans == {"matched_draws": 8}, plans
proposal = next(e for e in animated if e.get("skin_plan"))
plan = proposal["skin_plan"]
section, = plan["sections"]
assert section.get("projected_draws") == [[6, 3, -1], [3, 9, 0]], section
mesh = section.get("projected_mesh")
assert mesh and mesh["width"] == 2 and mesh["indices"] == (mod / "ib.buf").stat().st_size // 2, section
assert [(v["slot"], v["stride"], v["vertices"]) for v in mesh["streams"]] == [(3, 40, 900), (5, 32, 900), (6, 16, 900)], mesh
assert mesh.get("blend_groups") == [1, 2, 3, 30, 31, 32, 33, 99], mesh
assert mesh["blend_source"] == mesh["streams"][2]["source"]
assert split["position_windows"]["palette_projections"] == {"uncovered": 8}
indices = [i for i, in struct.iter_unpack("<H", (mod / "ib.buf").read_bytes())]
switched = capture(67, "empty", "private_rays", pose=True, toggle_pose=True)
before, after = [e["projected_raster"] for e in switched if "projected_raster" in e]
assert before["runs"] == [[0, 9], [9, 3]] and after["runs"] == [[0, 6], [6, 3]], (before, after)
assert before["channels"] == after["channels"] and before["colors"] == after["colors"], (before, after)
samples = sorted((e for e in switched if "projected_xyz" in e), key=lambda e: e["order"])
for replay, (sample, vertex) in enumerate(zip(samples, [indices[6], indices[3] - 1] * 2, strict=True)):
    scale = 0.5 if replay % 2 else 1.25
    expected = ((vertex + (0.05 if replay else 0)) * scale, 2 * scale, -3 * scale)
    assert all(abs(a - b) < 1e-5 for a, b in zip(sample["projected_xyz"], expected, strict=True)), sample
capture(71, "empty", "private_rays", pose=True)
capture(67, "empty", "private_rays", pose=True, raster_pose=True, hide_section=True)
capture(67, "empty", "private_rays", pose=True, raster_pose=True, hide_section=True, remap=True)
capture(67, "empty", "private_rays", pose=True, raster_pose=True, hide_section=True, remap=True, pixel_patch=True)
capture(67, "empty", "private_rays", pose=True, raster_pose=True, hide_section=True, remap=True, skip_only=True)
capture(67, "empty", "private_rays", pose=True, raster_pose=True, hide_section=True, native_section=True)
capture(67, "empty", "private_rays", pose=True, raster_pose=True, hide_section=True, hide_all=True)
capture(67, "empty", "private_rays", pose=True, raster_pose=True, hide_section=True, wide=True)
capture(67, "empty", "private_rays", pose=True, raster_pose=True, hide_section=True, short_tail=True)
large_events = capture(67, "empty", "private_rays", pose=True, raster_pose=True, hide_section=True, large_mesh=True)
if "--raster" in sys.argv:
    compact = [e["projected_raster"] for e in large_events if "projected_raster" in e]
    assert compact and all(r.get("constants", [])[:2] == [0xffffffff, 2] for r in compact), compact
diagnostics = run / "dx12_raster.jsonl"
if "--diagnostics" in sys.argv:
    diagnostics.unlink(missing_ok=True)
if "--capture" in sys.argv:
    existing_sessions = set((run / "dx12_diagnostics").glob("*"))
raster_events = capture(67, "empty", "private_rays", pose=True, raster_pose=True)
if "--capture" in sys.argv:
    sessions = set((run / "dx12_diagnostics").glob("*")) - existing_sessions
    assert len(sessions) == 1, sessions
    session, = sessions
    events = [json.loads(line) for line in (session / "timeline.jsonl").read_text().splitlines()]
    event, = [e for e in events if "mixed" in e["triggers"]]
    assert event["complete"] and event["counts"]["native"] == event["counts"]["private"] == 2, event
    assert "to_native" not in event["triggers"], event
    assert len(event["submissions"]) == 2 and "missing_build" in event["reasons"], event
    pictures = [event[k] for k in ("before", "current", "after")]
    assert all(pictures) and [p["frame"] for p in pictures] == [306, 307, 308], pictures
    # The second submission overwrites the native pixels before Present.
    pixels = subprocess.check_output(["powershell.exe", "-NoProfile", "-NonInteractive", "-Command", """
Add-Type -AssemblyName System.Drawing
foreach ($name in ([Console]::In.ReadToEnd() | ConvertFrom-Json)) {
    $bitmap = [Drawing.Bitmap]::FromFile([IO.Path]::GetFullPath($name))
    try {
        $pixel = $bitmap.GetPixel(0, 0)
        Write-Output "$($pixel.R) $($pixel.G) $($pixel.B)"
    } finally {
        $bitmap.Dispose()
    }
}
"""], input=json.dumps([p["file"] for p in pictures]), text=True, cwd=session)
    before, current, after = (tuple(map(int, line.split())) for line in pixels.splitlines())
    assert current == (13, 29, 37) and before == after and all(
        abs(a - b) <= 1 for a, b in zip(before, (26, 26, 38), strict=True)), pixels
    summary = json.loads((session / "summary.json").read_text(encoding="utf-8"))
    owner, = summary["owners"]
    assert owner["native"] == 2 and owner["paths"] == [r"Mods\skin\skin.ini"], summary
if "--diagnostics" in sys.argv:
    assert diagnostics.is_file(), "Missing raster diagnostics for the held-pose capture"
    raster_log = read_raster(diagnostics)
    native = [issue for issue in raster_log["issues"] if issue["outcome"] == "native"]
    assert raster_log["outcomes"]["native"] == 2 and raster_log["outcomes"]["private"] > 0
    assert {(issue["reason"], candidate["section"].split("\\")[-1])
            for issue in native for candidate in issue["candidates"]} == {
                ("missing_build", "Rest"), ("missing_build", "SecondSection")}
    assert not raster_log["dropped_entries"] and not raster_log["limited"]
capture(67, "empty", "private_rays", pose=True, raster_pose=True, shape_keys=True)
assert {e["frame"] for e in raster_events if e["type"] == "draw" and e["frame"] >= 300} == {300, 301, 600, 601}
if "--raster" in sys.argv:
    raster_report = analyze_events(raster_events)
    assert raster_report["guard_selections"]["raster"] == {"private": 8}
    assert raster_report["between_samples"]["native_draws"] == 2, raster_report["between_samples"]
if "--registration" in sys.argv:
    capture(71, "empty", "private_rays", pose=True, require_mod_id=True)
    capture(71, "empty", "private_rays", pose=True, check_vertex_view=True)
    if "--raster" in sys.argv:
        # The first matching draw arrives after the two-frame trace window.
        capture(71, "empty", "private_rays", pose=True, frames=6)
    for delay in (1, 2, 3):
        capture(71, "empty", "private_rays", pose=True, delayed_presents=delay)
    capture(71, "empty", "private_rays", pose=True, registration_result=-1)
    # The three R16 indices fit, but a raw load of the last DWORD would overrun the allocation.
    capture(71, "empty", "private_rays", pose=True, short_indices=True)
deformed = capture(67, "empty", "private_rays", pose=True, written_deltas=True)
first_pose, *replays = sorted((e for e in deformed if "projected_xyz" in e), key=lambda e: e["order"])
assert len(replays) == (3 if "--raster" in sys.argv else 0), replays
for replay in replays:
    x, y, z = replay["projected_xyz"]
    assert abs(x - 1.05) < 1e-5 and (y, z) == (2, -3), replay
    assert replay["projected_vectors"][5:7] == [0, 32767], replay
assert first_pose["projected_xyz"] == [1.125, 2, -3], first_pose
assert first_pose["projected_vectors"][5:7] == [23170, 23170], first_pose
assert analyze_events(deformed)["position_windows"]["deformation_projections"] == {"captured": 2, "stale": 6}
posed = capture(67, "empty", "private_rays", pose=True)
samples = sorted((e for e in posed if "projected_xyz" in e), key=lambda e: (e["order"], e["ordinal"]))
assert len(samples) == 4, samples
for replay, sample in enumerate(samples):
    vertex = indices[3] - 1
    assert sample["projected_builds"] == [e["ordinal"] for e in posed if e.get("skin_plan") and
                                          e["order"] == sample["order"]]
    assert sample["projected_vertex"] == vertex and sample["projected_blas_bytes"] > 0, sample
    x, y, z = sample["projected_xyz"]
    assert abs(x - vertex - (0.05 if replay else 0)) < 1e-5 and (y, z) == (2, -3), sample
    raster, = [e["projected_raster"] for e in posed if "projected_raster" in e and e["order"] == sample["order"]]
    assert raster["build"] == [sample["order"], sample["index"], sample["projected_builds"][-1]]
    assert raster["runs"] == [[0, 6], [6, 3]] and raster["ib_bytes"] == 36
    assert raster["channels"][1:] == [8, 34] and "colors" in raster and "previous_vb" not in raster
    assert raster["vectors"] - raster["vb"] == 900 * 12
    assert raster.get("constants") == [0xffffffff, 2, 29 if replay else 17, 0], raster
    assert sample["projected_vectors"] == [32767, 0, 0, 32767, 0, 0, 32767, -32767]
assert mesh["bounds"] == [[min(indices[start:start+n]) + base, max(indices[start:start+n]) + base]
                          for n, start, base in section["projected_draws"]], mesh
assert split["position_windows"]["mesh_projections"] == {"within_bounds": 8}
short = deepcopy(section)
short["projected_mesh"]["streams"][1]["vertices"] = max(high for low, high in mesh["bounds"])
assert projected_mesh_status([short]) == "vertex_range"
assert split["position_windows"].get("draw_projections") == {"consistent": 8}
assert split["position_windows"]["projection_outcomes"] == {"native": 8}
native, = [e for e in animated if e["type"] == "native" and e["count"] == 3]
selected = [[e["count"], e["start"], e["base"]] for e in emitted]
assert projection_outcome(selected, emitted, False) == "matching_ranges"
assert projection_outcome(selected, [*emitted, native], False) == "mixed_native"
shifted = dict(proposal, skin_plan=dict(plan, sections=[dict(section, first_vertex=1)]))
changed = analyze_events(shifted if e is proposal else e for e in animated)
assert changed["position_windows"]["skin_plans"] == {"matched_draws": 7, "unverified_indices": 1}
fetches = [p.get("fetch") for component in split["position_windows"]["components"] for p in component["passes"]]
assert [f and f["xyz"]["matches"] for f in fetches] == [["source"]] * 8, fetches
assert [f["channels"]["lanes"] for f in fetches] == [[0, 1]] * 2 + [[0, 3]] * 6
assert [(f["masked"]["mask"], f["masked"]["bytes"]) for f in fetches] == [(0, 4)] * 2 + [(0xffffffff, 12)] * 6
palettes = split["position_windows"].get("palettes", [])
assert len(palettes) == 8, palettes
for replay, candidate in enumerate(palettes):
    span, = candidate["ranges"]
    assert (span["first"], span["count"]) == (300, 1)
    assert span["words"] == list(struct.unpack("<12I", struct.pack(
        "<12f", 1, 0, 0, 0.05 if replay >= 2 else 0, 0, 1, 0, 0, 0, 0, 1, 0)))
probe = next(e for e in animated if e.get("raster_inputs", {}).get("palette_ranges"))
rebased = analyze_events(dict(e, vb=e["vb"] - 12, vb_bytes=e["vb_bytes"] + 12, base=1)
                          if e is probe else e for e in animated)
assert [p["fetch"] for c in rebased["position_windows"]["components"] for p in c["passes"]] == fetches
bindings = probe["raster_inputs"]
request, = bindings["palette_ranges"]
for selection in (dict(request, projected_draws=[[9, 0, 0], [3, 9, 0]]), dict(request, mesh_scale=0.8)):
    switched = dict(bindings, palette_ranges=[selection])
    changed = analyze_events(dict(e, raster_inputs=switched) if e is probe else e for e in animated)
    assert changed["position_windows"]["draw_projections"] == {"changed": 8}
conflict = dict(bindings, palette_ranges=[request, dict(request, first=301), dict(request, owner=2),
                                          dict(request, owner=3, count=2)])
competing = analyze_events(dict(e, raster_inputs=conflict) if e is probe else e for e in animated)
assert [p["owner"] for p in competing["position_windows"]["palettes"]] == [2] * 8
assert competing["position_windows"]["skin_plans"] == {"indices_only": 8}
writer = next(e for e in animated if "skin_cache" in e)
output, = [v for v in writer["views"] if v["kind"] == 3]
# Replay the first sampled draw with its XYZ SRV pointed at a separate cache from the preceding frame.
current = next(e for e in animated if e["type"] == "submit" and e["record"] == writer["record"])
frame = [e for e in animated if e.get("record") == current["record"] and e.get("order", current["order"]) == current["order"]]
prior = dict(current, record=current["record"] + 1, frame=current["frame"] - 1, order=current["order"] - 1)
target = dict(output, resource=10001, va=0x400000000, bytes=60)
dispatch = dict(writer, record=prior["record"], frame=prior["frame"], views=[target if v is output else v for v in writer["views"]])
samples = [dict(e, record=prior["record"], order=prior["order"]) for e in frame
           if e["type"] == "sample" and e["ordinal"] == writer["ordinal"]]
rotated = [dict(e, vertex_views=dict(e["vertex_views"], xyz=target)) if "vertex_views" in e else e for e in frame]


def previous_writers(submission, *commands, producer=dispatch, replay=rotated):
    report = analyze_events([submission, producer, *samples, *commands, *replay])
    return [p["fetch"]["xyz"].get("previous_writer")
            for c in report["position_windows"]["components"] for p in c["passes"]]


previous = [(prior["order"], prior["index"], writer["ordinal"])] * 2
earlier = [dict(e, palette_words=palettes[2]["ranges"][0]["words"]) if "palette_words" in e else e for e in samples]
paired = analyze_events([prior, dispatch, *earlier, *rotated])["position_windows"]["palettes"]
assert len(paired) == 2
for pair in paired:
    assert pair["ranges"] == palettes[0]["ranges"]
    assert pair.get("previous_ranges") == [dict(palettes[2]["ranges"][0], writer=previous[0])], pair
no_rows = [dict(e, palette_words=[]) if "palette_words" in e else e for e in earlier]
unpaired = analyze_events([prior, dispatch, *no_rows, *rotated])["position_windows"]["palettes"]
assert unpaired == palettes[:2]
copy = dict(type="copy", record=prior["record"], ordinal=writer["ordinal"] + 1, src_id=output["resource"],
            dst_id=target["resource"], dst_offset=48, bytes=4)
assert previous_writers(prior, copy) == previous
partial = [dict(e, partial_tables=True) if e["type"] == "draw" else e for e in rotated]
assert previous_writers(prior, replay=partial) == previous
assert previous_writers(prior, producer=dict(dispatch, partial_tables=True)) == [None, None]
assert previous_writers(prior, dict(copy, dst_offset=44)) == [None, None]
upload = next(e for e in rotated if e["type"] == "copy" and e["ordinal"] < writer["ordinal"])
overwrite = [dict(e, dst_id=target["resource"], dst_offset=12, bytes=4) if e is upload else e for e in rotated]
assert previous_writers(prior, replay=overwrite) == [None, None]
shifted = dict(dispatch, views=[dict(target, first=4) if v is target else v for v in dispatch["views"]])
assert previous_writers(prior, producer=shifted) == [None, None]
assert previous_writers(dict(prior, generation=current["generation"] + 1)) == [None, None]
assert previous_writers(dict(prior, queue=current["queue"] + 1)) == [None, None]

between = next(e for e in animated if e["type"] == "dispatch" and e["record"] == probe["record"]
               and writer["ordinal"] < e["ordinal"] < probe["ordinal"])
for reg, expected in ((1, palettes), (0, [])):
    binding = dict(between, views=[*between.get("views", []), dict(output, reg=reg)])
    report = analyze_events(binding if e is between else e for e in animated)
    assert report["position_windows"]["palettes"] == expected, reg
assert split["inline_tables"] == {"unchanged": 15, "changed": 1}
assert split["inline_access"] == {"hit_attributes": 12, "status_only": 4}
visibility, = [p for p in split["inline_profiles"] if p["access"] == "status_only"]
assert (visibility["space"], visibility["reg"], visibility["constant_flags"], visibility["flags"],
        visibility["mask"]) == (2, 14, 513, 4, 255)
assert (visibility["param"], visibility["index"]) == (6, 1)
for profile in split["inline_profiles"]:
    if profile["access"] == "hit_attributes":
        assert (profile["space"], profile["reg"]) == (1, 14) and "mask" not in profile
        assert {207, 208, 209, 210} <= set(profile["operations"])
late = [path for path in split["candidates"] if path["indirect"] and path["inline"]]
assert [path["instance"][1] for path in late] == [55, 23, 17]
assert all((path["space"], path["register"]) == (2, 14) for path in late)
assert all(path["inline_shaders"] == {"cs": visibility["shader"]} for path in late)
unknown = analyze_events(dict(e, inline_queries={"cs": []}) if e.get("cs") == visibility["shader"] else e
                         for e in animated)
assert unknown["reasons"]["unresolved_inline_query"] == 4
assert not any(path["indirect"] and path["inline"] for path in unknown["candidates"])
missing = analyze_events(e for e in animated if not ("submitted_as" in e and
                         (e["order"], e["index"], e["ordinal"]) == late[0]["consumer"]))
assert missing["inline_tables"]["missing_submission"] == 1
assert all(p["consumer"] != late[0]["consumer"] for p in missing["candidates"])
assert split["mesh_builds"] == {"built": 1}, split["mesh_builds"]
build, = split["mesh_results"]
assert (build["vertices"], build["draws"], build["indices"]) == (900, 2, 4524)
stale = analyze_events(dict(e, skin_write=0) if e is emitted[1] else e for e in animated)
assert stale["mesh_builds"] == {"inconsistent_draws": 1}
fallback = [path for path in split["candidates"] if path["instance"][1] == 23]
assert [(path["raygen"], path["indirect"], path["inline"]) for path in fallback] == [
    ("Trace", False, None), ("TraceNative", False, None), ("Trace", True, None),
    ("TraceNative", True, None), ("TraceNative", True, None), ("TraceNative", True, None),
    (None, False, ["cs"]), (None, False, ["ps"]), (None, False, ["cs"]), (None, True, ["cs"])]
events = capture(0, "DRAWN")
report = analyze_events(events)
assert report["mesh_builds"] == {"built": 1}, report["mesh_builds"]
assert report["mesh_at_use"] == {"built_before_use": 6, "shared_blas": 3}
incomplete = analyze_events(e for e in events if "mesh_bytes" not in e)
assert incomplete["mesh_at_use"] == {"no_confirmed_build": 6, "shared_blas": 3}
assert report["mesh_results"][0]["indices"] * 4 == (mod / "ib.buf").stat().st_size
paths = report["candidates"]
assert [(path["instance"][1], path["raygen"], path["indirect"], path["inline"]) for path in paths] == [
    (instance, raygen, indirect, inline)
    for instance in (17, 23)
    for raygen, indirect, inline in [("Trace", False, None), ("Trace", True, None), (None, False, ["cs"])]
], report
inputs = next(e["cb_source"]["resource"] for e in events if "skin_cache" in e)
surface, = report["hit_programs"]
assert {(b["type"], b["reg"]) for b in surface["declarations"]["closest"]} == {
    (0, 3), (0, 4), (0, 5), (2, 8), (2, 9), (7, 13), (7, 11), (7, 12), (7, 16)}
assert surface["primitive_reads"] == {"closest": [
    dict(op=139, space=0, reg=13, count=1, inputs=[0]),
    dict(op=139, space=3, reg=11, count=2, inputs=[1],
         selector=dict(cbuffer=True, space=0, reg=5, element=3, offset=0, shift=0, mask=0xffffffff)),
    dict(op=66, space=0, reg=9, count=2, inputs=[2]),
    dict(op=139, space=0, reg=16, count=1, inputs=[1]),
]}, surface
cbvs = [e["roots"][0]["address"] for e in events if "skin_cache" in e]
for first, address, direct, indirect in zip((40, 41), cbvs, paths[::3], paths[1::3], strict=True):
    assert direct["raygen_address"] == indirect["raygen_address"] != 0
    view = dict(space=0, register=8, resource=inputs, first=first, elements=1, format=42)
    streams = [dict(space=3, register=11 + i, resource=inputs, first=4 * i, elements=1, format=39) for i in range(2)]
    active = first - 40
    streams[active]["candidate_reads"] = {"closest": [2]}
    assert direct["trace_records"] == indirect["trace_records"] == [
        dict(site=0, index=578, groups=["Surface"], users=dict(known=2, unknown_rows=0, unknown_sites=0),
             program=0, buffers=[view, *streams], textures=[],
             selectors=[dict(stage="closest", read=2, status="constant", offset=72, register=11 + active)],
             cbvs=[dict(space=0, register=3, address=address, bytes=256)])]
for path in paths:
    assert (path["space"], path["register"]) == (1, 14)
    assert path["skin"][1] == path["effective"][0]["vb"]
    assert path["effective"][0]["count"] * 4 == (mod / "ib.buf").stat().st_size
    if path["raygen"]:
        assert path["base_groups"] == [["Surface"]]

# Remove evidence from the completed trace without issuing unsafe GPU work.
unordered = analyze_events(e for e in events if e["type"] != "wait")
assert not unordered["candidates"] and not unordered["skinned_geometry"]
other_dispatch = analyze_events(dict(e, dispatch=e["dispatch"] + 1) if e["type"] == "skin" else e for e in events)
assert not other_dispatch["skinned_geometry"]
assert all(path["skin"] is None for path in other_dispatch["candidates"])
assert report["joins"]["draw_to_instance"]["ambiguous"] == 3
samples = [event for event in events if "rows" in event]
assert [event["rows"][0][1] for event in samples] == [17, 23, 31]
assert [event.get("geometry_counts") for event in samples] == [[2, 2]] * 3
assert [event["cb_words"] for event in events if "cb_words" in event] == [
    words for instance in (17, 23, 31) for words in ([2, 0, 0, 0, 16], [1, 8, 2, 2, 16], [instance])]
windows = report["position_windows"]
triangle, = [e for e in events if e["type"] == "draw" and e["count"] == 3]
assert triangle["raster_inputs"]["override_hashes"] == [0xb9fef0dd]
assert [(r["hash"], r["first"], r["count"]) for r in triangle["raster_inputs"].get("palette_ranges", [])] == [
    (0xb9fef0dd, 300, 1)]
assert "projected_draws" not in triangle["raster_inputs"]["palette_ranges"][0]
assert any(e["type"] == "native" and e["record"] == triangle["record"] and e["draw"] == triangle["draw"] for e in events)
assert report["verified_index_ranges"] == 12
assert windows["cache_status"] == {"verified_views": 4, "changed_views": 2}
assert windows["index_coverage"] == {"spans_or_gap": 4}
assert [e["bounds"] for e in events if "bounds" in e] == [[0, 2], [0, 299]] * 6

# Observation without the mesh pass must recover the indices at the later copy transition.
config = run / "d3dx.ini"
original_config = config.read_bytes()
try:
    subprocess.run([sys.executable, here.parent / "common/make_ini.py", config, "System.check_foreground_window=0",
                    "Rendering.dx12_debug_layer=1", "Hunting.dx12_trace_rays=1", "Hunting.dx12_trace_ray_meshes=0",
                    "Logging.log_level=info", "Logging.unbuffered=1"], check=True)
    observed = capture(0, "DRAWN")
finally:
    config.write_bytes(original_config)
for trace_events, analysis in ((events, report), (observed, analyze_events(observed))):
    record = next(e["record"] for e in trace_events if e["type"] == "rays")
    output = next(e["src_id"] for e in reversed(trace_events) if e["type"] == "copy" and e["record"] == record)
    assert [e["outputs"] for e in analysis["output_uses"] if e["raygen"]] == [[output]] * 6
assert [e["bounds"] for e in observed if "bounds" in e] == [[0, 2], [0, 2], [0, 299]] * 3
deferred, = [e for e in observed if e["type"] == "indices" and e["deferred"] and e["sample"] == "queued"]
before_read, = [e for e in observed if e.get("record") == deferred["record"] and
                e.get("ordinal") == deferred["ordinal"] - 1 and e["type"] == "transition"]
for offset, expected in [(0, 6), (deferred["count"] * 4, 12)]:
    overwrite = dict(before_read, type="copy", dst_id=deferred["resource"], dst_offset=offset, bytes=4,
                     src_id=0, src_offset=0)
    modified = analyze_events(overwrite if e is before_read else e for e in observed)
    assert modified["verified_index_ranges"] == expected
    assert modified["index_refusals"]["overlapping_copy"] == 12 - expected
rest, = windows["source_meshes"]
assert (rest["hash_vb"], rest["hash_vb_srv"], rest["offset"], rest["bytes"]) == ("301bdffa", "b9fef0dd", 16, 36)
assert windows["geometry"] == {"partitioned": 4, "unresolved": 2}, windows
for build in windows["examples"]:
    assert [interval[:2] for interval in build["intervals"]] == [[0, 2], [2, 3]]
    assert all(writer[:2] == build["blas"][:2] for _, _, writer in build["intervals"])
overlapping = [dict(e) for e in events]
for e in overlapping:
    if e.get("cb_words") == [1, 8, 2, 2, 16]:
        e["cb_words"] = [1, 8, 1, 2, 16]
    if e.get("submitted_window", {}).get("output") == [36, 12]:
        e["submitted_window"] = dict(e["submitted_window"], output=[24, 12])
overlap = analyze_events(overlapping)
assert overlap["position_windows"]["geometry"] == {"overlap": 4, "unresolved": 2}
shifted = analyze_events(dict(e, cb_words=[1, 9, 2, 2, 16]) if e.get("cb_words") == [1, 8, 2, 2, 16] else e for e in events)
assert shifted["position_windows"]["cache_status"]["invalid_window"] == 2
refit, = [e for e in events if e["type"] == "blas" and e["src"] == e["dst"]]
for sample in samples:
    candidate, = sample["mesh_candidates"]
    assert candidate["build"] == [sample["order"], sample["index"], refit["ordinal"]]
    assert candidate["geometry"] == 1
    assert candidate["blas"] == sample["rows"][0][0]
    if sample["rows"][1][2]:
        assert candidate["reason"] == "shared_blas" and "row" not in candidate
    else:
        draw, = paths[0]["effective"]
        assert candidate["packed"] and candidate["skin_write"] == next(e["skin_write"] for e in events if e["type"] == "skin")
        assert candidate["output"] == paths[0]["skin"][1] and candidate["row"] == 0
        assert candidate["runs"] == [[draw["ib"] + draw["start"] * 4, 4, draw["count"], 0, draw["base"]]]
print("DXR: hidden geometry, split materials, multi-row replay, late descriptors, guarded ray dispatches, status and attribute queries OK")
