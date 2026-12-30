# make_mod.py <mods dir> <mode>: a character mod that replaces a skinned mesh, for skin.exe (check.sh
# lists the skin.exe arguments each mode is for and what it has to show)
# mode 0: vb0 = the mod's position buffer; mode 1: vb0 = what its compute shader made of a copy of it;
# mode 2: mode 0 without handling = skip on its skin section, as some hair sections have it;
# mode 3: mode 2 that binds the game's vb0 back after its draw; mode 4: the same with a copy of it;
# mode 5: an older mod that goes by ...Position (a hash D3D12 never gives) and ...VertexLimitRaise, no ...Blend
# mode 6: mode 5 plus another such mod for a different mesh of as many vertices: neither may be taken
# mode 7: mode 5, for skin.exe second: the second mesh has as many vertices as the mod's and no mod
# mode 8: mode 5, for skin.exe drawfirst, with draws that check vb0 and vb2 only (try.sh swaps harness.ini)
# mode 9: mode 5, for skin.exe unhashed second second_at=10: weights nothing has a hash of
# mode 10: mode 5, for skin.exe reuse_at=10: the buffer skinned to had another mesh of as many vertices first
# mode 11: mode 5, for skin.exe replace_at=10: a mesh of another size takes over the address a mesh of the mod's size was noted at
# mode 12: mode 0 that copies so0 after its draw and binds the copy as vb0 of its ...IB draw: so0 is as large as the mod's
#          900 vertices, more than the game's buffer of 300 has
# mode 13: mode 0 whose ...IB draw is made with shaders of its own that read IniParams (t120) and a buffer
#          of its own at b13, which the game's root signature has nothing for: green if both came through
# mode 14: mode 13 with a region of the game's constant buffer at b13; requires skin.exe bindings
# mode 15: mode 13 with a null SRV saved and rebound at t0; requires skin.exe bindings
# mode 22: numbered overrides with explicit DX12 skinning roles
# mode 23: consecutive numbered overrides with legacy resize and binding commands
# modes 24–26: the draw's skinned vertices through implicit copy, explicit copy, or an SRV reference
# modes 27–29: infer skinning from conditional bindings.
# Mode 28 renames the position, UV, resize and index sections.
# Mode 29 uses those names with a hash-only output override.
# Modes 30 and 31 mention the second mesh's IB in a disabled branch or a different draw.
# Mode 32 shares a buffer directory and mode 33 mixes resize and hash-only outputs.
# Modes 34 and 35 put the bindings in a CommandList and before a branch join.
# Modes 36 and 37 use a renamed UV override as the only evidence, active or inactive.
# Mode 38 shares the original IB, with the override enabled only on the first mesh.
# Mode 39 restores a temporary IB without drawing. Mode 42 draws before restoring.
# Mode 40 keeps the IB in a separate directory. Mode 41 adds metadata to the output.
# Mode 43 draws decoration with its own geometry during the second mesh's draw.
# Mode 44 submits the replacement in post commands. Mode 45 reserves extra output capacity.
# Mode 46 splits the overrides across INIs in one namespace. Mode 47 pads the UV buffer.
# Modes 48, 54 and 55 exercise an active, inactive and newly enabled original-weight override.
# Modes 49 and 50 use an instanced skin draw and the original weights, respectively.
# Modes 51 and 52 bind the IB through a resource reference and resolve the UV slot at runtime.
# Mode 53 declares the same output capacity with a different element count and stride.
# Mode 60 adds unmatched IB and output hashes to mode 27.
# Modes 61 and 62 exercise pending skinning with a decoration draw or a non-indexed caller.
# Mode 63 draws the decoration with the pending mesh's IB binding.
# Mode 64 retries the pending mesh with its positions and rebinds the same IB.
# Mode 65 changes an elementwise transform's parameter, then its inherited buffer.
# Mode 66 skips the game draw with a replacement IB but no replacement draw.
# Modes 68 and 69 exceed the inherited IB or read one index into upload padding.
# Mode 70 replaces the first and last BLAS slots and hides the two in between.
# Mode 72 uses the same two index runs with opposite texture assignments in two slots.
# Mode 73 rewrites one UAV texture between the two material runs.
# Mode 74 uses the large replacement index count from a mixed four-slot BLAS.
# Modes 76–79 select a palette range, animate game bones, chain a vertex-dependent transform,
# or reject a shader whose input is larger than the game view.
# Mode 80 matches a stream output to the draw and skins with the D3D11 bone rows.
# Mode 82 uses mode 22's explicit Position but issues the draw from Blend.
# Modes 83 and 84 hide one mesh by its original position buffer.
# Mode 85 combines a position skip with a replacement identified by its UV stream.
# Mode 86 restricts the skip to the original vertex count at dispatch.
# Modes 92–97 share a skinning list across LODs. Only 92 has the current weights hash.
# 94 changes a caller's guard and 95 lacks the last 40 input vertices.
import os, struct, sys
out, mode = sys.argv[1], int(sys.argv[2])
bone_mode = mode if 76 <= mode <= 79 else None
skip_only = mode == 66
split_draws = mode in (67, 71, 72, 73, 75)
inherited = mode == 68
padding = mode == 69
large_scene = mode == 74
joined_parts = mode == 70 or large_scene
if skip_only or inherited or padding or joined_parts or bone_mode:
    mode = 0
candidate_fanout = mode == 60
decoration_with_pending_skin = mode in (61, 63)
decoration_rebinds_ib = mode == 61
nonindexed_caller = mode == 62
retry_pending_skin_draw = mode == 64
if candidate_fanout:
    mode = 27
elif decoration_with_pending_skin or nonindexed_caller or retry_pending_skin_draw:
    mode = 23
os.makedirs(out, exist_ok=True)
if mode in (83, 84, 85, 86, 87):
    position = '5e00b291' if mode == 83 else 'b96ad156'
    with open(os.path.join(out, 'hide.ini'), 'w') as f:
        f.write(f'[TextureOverridePosition]\nhash = {position}\nhandling = skip\n')
        if mode == 87:
            f.write('''
[ShaderRegexSkinCount]
shader_model = vs_5_0
if DRAW_TYPE == 1 && @so0
    if vs-cb0->Uint(0) == 300 && cs-cb0->Uint(0) == 300 && vs-cb0->Uint(4) == -1
        checktextureoverride = vb0
    endif
endif
''')
        if mode == 86:
            f.write('match_vertex_count = 300\n')
    if mode != 85:
        sys.exit(0)
    mode = 81
GX, GY = 30, 30
pos, blend, ib = bytearray(), bytearray(), bytearray()
for y in range(GY):
    for x in range(GX):
        source_index = y * GX + x if split_draws else 0
        pos += struct.pack('<10f', 0.1 + 0.4 * x / (GX - 1), -0.2 + 0.4 * y / (GY - 1), 0.5,
                           source_index, 0, 1, 1, 0, 0, 1)
        blend += struct.pack('<4f4I', 1, 0, 0, 0, 0, 0, 0, 0)
count = 0
for y in range(GY - 1):
    for x in range(GX - 1):
        a = y * GX + x
        ib += struct.pack('<6I', a, a + 1, a + GX, a + 1, a + GX + 1, a + GX)
        count += 6
if large_scene:
    # Repeat complete triangles to keep the bar's silhouette and the existing ray probes.
    count = 871425
    ib = (ib * (1 + 4 * count // len(ib)))[:4 * count]
draws = '' if skip_only else f'drawindexed = {count}, 0, 0'
binding = 'handling = skip\nib = ResourceSkinIB'
if joined_parts or mode in (72, 73, 75):
    binding = 'match_first_index = 0\n' + binding
    parts = ''
    for part in range(3):
        start = (7 * (20 - 1) + part) * 6
        parts += f'''

[TextureOverridePart{part}]
hash = 52a140fd
match_first_index = {start}
handling = skip
ib = ResourceSkinIB
'''
    if joined_parts:
        draws += parts + 'drawindexed = 3, 0, 0'
if inherited:
    binding = f'if 0\n{binding}\nendif'
if inherited or padding:
    draws = f'drawindexed = 3, {count - 2}, 0'
if split_draws:
    # Submit the upper band first. Rows 7 through 9 belong to neither material.
    with open(os.path.join(out, 'uv.buf'), 'wb') as uv:
        for y in range(GY):
            for x in range(GX):
                u, v = x / (GX - 1), y / (GY - 1)
                uv.write(struct.pack('<4x2e2f8x', u, v, 1 - u, v))
        uv.write(bytes(24))
    row = (GX - 1) * 6
    batches = [(count - 10 * row, 10 * row, 10 * GX), (7 * row, 0, -1)]
    values = list(struct.unpack(f'<{count}I', ib))
    draws = ''
    side = 127
    tiles = [struct.pack(f'<{side * side}I', *(0x800000 | tile << 16 | y << 8 | x
                                             for y in range(side) for x in range(side))) for tile in range(2)]
    with open(os.path.join(out, 'tiles.buf'), 'wb') as payload:
        payload.writelines(reversed(tiles))
    for band, (n, start, base) in enumerate(batches, 1):
        with open(os.path.join(out, f'band{band}.dds'), 'wb') as texture:
            texture.write(struct.pack('<4s7I44x', b'DDS ', 124, 0x100f, side, side, side * 4, 0, 1))
            texture.write(struct.pack('<II4s20xI16x5I', 32, 4, b'DX10', 0x1000, 42, 3, 0, 1, 0))
            tile = tiles[2 - band]
            if mode == 75:
                split = 38 * side * 4
                tile = tiles[band - 1][:split] + tile[split:]
            texture.write(tile)
    generated = mode == 73 and 'auxiliary' not in sys.argv
    for reverse in ([True, False] if mode == 72 else [False]):
        if draws:
            draws += parts
        draws += 'vb1 = ResourceBandUV\n'
        for band, (n, start, base) in enumerate(batches, 1):
            diffuse = 1 if mode == 75 else 3 - band if reverse else band
            if generated:
                draws += f'cs-t0 = ResourceBand{3 - diffuse}\nrun = CustomShaderTile\n'
            color = 'ResourceTile' if generated else f'ResourceBand{diffuse}'
            draw = f'ps-t0 = {color}\nps-t1 = ResourceBand{3 - diffuse}\ndrawindexed = {n}, {start}, {base}\n'
            draws += f'if !$mod_enabled\n{draw}endif\n' if mode == 71 and band == 2 else draw
    if 'auxiliary' in sys.argv:
        draws += """
if $effect
    run = CustomShaderExtra
endif
$effect = 1 - $effect

[Constants]
global $effect = 0

[CustomShaderExtra]
vs = extra.hlsl
drawindexed = 3, 0, 0
"""
        with open(os.path.join(out, 'extra.hlsl'), 'w') as shader:
            shader.write("""float4 main(float3 p : POSITION, out float2 coords : TEXCOORD) : SV_Position
{
    coords = p.xy;
    return float4(p.xy, 2, 1);
}""")
    if mode in (73, 75):
        draws += parts
    draws += '\n[ResourceBandUV]\ntype = Buffer\nstride = 24\nfilename = uv.buf\n'
    for band in range(1, len(batches) + 1):
        draws += f'\n[ResourceBand{band}]\nfilename = band{band}.dds\n'
    if generated:
        with open(os.path.join(out, 'tile.hlsl'), 'w') as shader:
            shader.write('''Texture2D<uint> source : register(t0);
RWTexture2D<uint> tile : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (all(id.xy < 127)) tile[id.xy] = source.Load(int3(id.xy, 0)) ^ 0x10000;
}
''')
        draws += '''
[ResourceTile]
type = Texture2D
format = R32_UINT
width = 127
height = 127
mips = 1
array = 1
msaa = 1
mode = uav

[CustomShaderTile]
cs = tile.hlsl
cs-u0 = ResourceTile
dispatch = 16, 16, 1
post cs-u0 = null
post cs-t0 = null
'''
    with open(os.path.join(out, 'draws.buf'), 'wb') as stream:
        for n, start, base in batches:
            stream.write(struct.pack('<IIIiI', n, 1, start, base, 0))
            for i in range(start, start + n):
                values[i] -= base
    ib = struct.pack(f'<{count}H', *values)
V = GX * GY
if 100 <= mode <= 104:
    from ctypes import c_float
    def coordinate(start, n, steps):
        scale = c_float(c_float(.6).value * n).value
        return c_float(start).value + c_float(scale / steps).value
    for i in range(60):
        struct.pack_into('<3f', pos, i * 40, coordinate(-.8, i % 20, 19), coordinate(-.3, i // 20, 14), .5)
        if mode == 101:
            struct.pack_into('<2f', blend, i * 32, .5, .5)
    del ib[:2 * (GX - 1) * 24]
    count = len(ib) // 4
    if mode in (103, 104):
        missing = .95 if mode == 103 else 1.
        blend[60 * 32:] = struct.pack('<4f4I', missing, 1 - missing, 0, 0, 1, 0, 0, 0) * (V - 60)
if mode == 95:
    del pos[-40 * 40:]
    del blend[-40 * 32:]
open(os.path.join(out, 'pos.buf'), 'wb').write(pos)
if mode == 97:
    struct.pack_into('<I', blend, 16, 1)
open(os.path.join(out, 'blend.buf'), 'wb').write(blend)
open(os.path.join(out, 'ib.buf'), 'wb').write(ib)
if 92 <= mode <= 104:
    with open(os.path.join(out, 'uv.buf'), 'wb') as f:
        f.write(bytes(4 * (len(pos) // 40)))
    with open(os.path.join(out, 'skin.ini'), 'w') as f:
        if mode == 102:
            V += 40
            f.write('[Constants]\nglobal $active = 0\n[CommandListMaterial]\nchecktextureoverride = ps-t1\n')
        def skin_body(name, value):
            return f'''[CommandList{name}]
handling = skip
vb2 = ResourceSkinBlend
if DRAW_TYPE == 1
    vb0 = ResourceSkinPosition
    draw = {V}, 0
{value}
endif
'''
        if mode in (98, 99):
            f.write('[Constants]\nglobal $skin_state = 0\n')
            f.write(skin_body('SkinBody', '    $skin_state = 1'))
            f.write(skin_body('OtherBody', f'    $skin_state = {1 if mode == 98 else 2}'))
        else:
            f.write(skin_body('SkinBody', '    $active = 1' if mode == 102 else ''))
        f.write('''
[ResourceSkinPosition]
type = Buffer
stride = 40
filename = pos.buf

[ResourceSkinBlend]
type = Buffer
stride = 32
filename = blend.buf

[ResourceSkinUV]
type = Buffer
stride = 4
filename = uv.buf

[ResourceSkinIB]
type = Buffer
format = DXGI_FORMAT_R32_UINT
filename = ib.buf
''')
        for level, (weights, uv, output, index) in enumerate((
            ('0bad1000', '0bad1001', '0bad1002', '0bad1003'),
            ('69bfccb7' if mode == 92 else '0bad2000', 'bac59802', 'd0c85681', '52a140fd'),
            ('0bad3000', '0bad3001', '0bad3002', '0bad3003'),
        )):
            if mode >= 100 and level:
                break
            call = 'run = CommandListSkinBody'
            if mode in (98, 99) and level == 2:
                call = 'run = CommandListOtherBody'
            if mode == 94 and level == 2:
                call = f'if DRAW_TYPE == 1\n    {call}\nendif'
            if mode == 96 and level == 1:
                call = f'auto_lod = 0\n{call}'
            f.write(f'''
[TextureOverrideWeights{level}]
hash = {weights}
{call}

[TextureOverrideUV{level}]
hash = {uv}
vb1 = ResourceSkinUV

[TextureOverrideOutput{level}]
hash = {output}
override_byte_stride = 40
override_vertex_count = {V}

[TextureOverrideIndex{level}]
hash = {index}
handling = skip

[TextureOverridePart{level}]
hash = {index}
match_first_index = 0
{'run = CommandListMaterial' if mode == 102 else ''}
ib = ResourceSkinIB
drawindexed = {count}, 0, 0
''')
    sys.exit(0)
if mode == 81:
    with open(os.path.join(out, 'skin.ini'), 'w') as f:
        f.write(f'''[TextureOverrideCoordinates]
hash = bac59802
filter_index = 37

[TextureOverrideWeights]
hash = 69bfccb7
match_vertex_count = 300
checktextureoverride = vb1
if vb1 == 37 && vb1->size == 1200 && vb1->stride == 4
    ResourceSaved = ref vb1
    if ResourceSaved === null
        vb0 = ResourcePosition
        vb2 = ResourceWeights
        handling = skip
        draw = {V}, 0
    endif
endif

[ResourceSaved]

[ResourcePosition]
type = Buffer
stride = 40
filename = pos.buf

[ResourceWeights]
type = Buffer
stride = 32
filename = blend.buf
''')
    sys.exit(0)
animation = '''struct Vertex { float3 position; float3 normal; float4 tangent; };
StructuredBuffer<Vertex> Live : register(t50);
RWStructuredBuffer<Vertex> Output : register(u5);
'''
animate = '\trun = CustomShaderAnim\n\tvb0 = ResourceAnimated'
if mode == 80:
    animation_groups = (V + 63) // 64
    animation_inputs = 'cs-t50 = ref ResourcePalette'
    animation = '''struct Vertex { float3 position; float3 normal; float4 tangent; };
tbuffer Bones : register(t50) { float4 rows[6]; };
RWStructuredBuffer<Vertex> Output : register(u5);
float3 transform(uint first, float3 p) {
    float4 position = float4(p, 1);
    return float3(dot(rows[first], position), dot(rows[first + 1], position), dot(rows[first + 2], position));
}
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= %d) return;
    Vertex v = Output[id.x];
    v.normal = transform(0, transform(3, float3(-0.8, -0.3, 0.5)));
    v.position.xy += v.normal.xy;
    Output[id.x] = v;
}
''' % V
    animate = '''	$previous = $claim
	$claim = @so0
	$source = @vb0
	ResourcePalette = ref vs-t0
	if @ResourcePalette != 0 && @ResourcePalette == @vs-t0
		run = CustomShaderAnim
	endif'''
    binding = '''handling = skip
if $claim != 0 && @vb0 == $claim && @vb0 != $source && @vb3 == $previous && @vb3 != $claim
    ResourceGameVb0 = ref vb0
    vb0 = ref ResourceAnimated
    ib = ResourceSkinIB'''
    draws += '''
    vb0 = ref ResourceGameVb0
endif

[Constants]
global $claim = 0
global $previous = 0
global $source = 0

[ResourcePalette]'''
elif mode == 65:
    open(os.path.join(out, 'zero.buf'), 'wb').write(bytes(len(pos)))
    animation += '''Texture1D<float4> params : register(t120);
[numthreads(1, 1, 1)]
void main(uint i : SV_DispatchThreadID) {
	Output[i].position.x += Live[i].normal.z * params[88].x;
}
'''
    animation_groups = V
    animation_inputs = ''
    animate = '''	x88 = (FRAME_NUMBER >= 10) * 0.4
	if FRAME_NUMBER >= 20
		cs-t50 = copy ResourceZero
	else
		cs-t50 = copy ResourceSkinPosition
	endif
''' + animate
else:
    animation_groups = (V + 63) // 64
    animation_inputs = 'ResourceLive = copy vb0\ncs-t50 = ref ResourceLive'
    animation += '''[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
	uint i = id.x;
	if (i >= %d) return;
	uint count, stride;
	Live.GetDimensions(count, stride);
	Vertex v = Output[i];
	v.position.x += 0.4;
	// Off the row the harness looks at when the game's vertices did not come through
	if (count != 300)
		v.position.y += 0.6;
	else if (stride != 40)
		v.position.y -= 0.6;
	else if (Live[0].position.x > -0.79 || Live[0].position.x < -0.81)
		v.position.y += 0.3;
	Output[i] = v;
}
''' % V
bone_commands = ''
if bone_mode == 76:
    matrices = [0.0] * 64
    matrices[2 * 16 + 3] = 0.4
    with open(os.path.join(out, 'bones.buf'), 'wb') as f:
        f.write(struct.pack('<64f', *matrices))
    bone_commands = '\tcs-t2 = ref ResourceBones->Region(128, 64)\n'
elif bone_mode:
    bone_commands = '\trun = CustomShaderBones\n'
    if bone_mode == 78:
        bone_commands += '\trun = CustomShaderScaleBones\n'
    bone_commands += '\tcs-t2 = ref ResourceBones\n'
open(os.path.join(out, 'anim.hlsl'), 'w').write(animation)
open(os.path.join(out, 'skin.ini'), 'w').write('''[TextureOverrideSkinBlend]
hash = 69bfccb7
vb2 = ResourceSkinBlend
if DRAW_TYPE == 1
%s%s
%s%s
%sendif

[TextureOverrideSkinIB]
hash = 52a140fd
%s
%s

[CustomShaderAnim]
cs = anim.hlsl
%s
cs-u5 = copy ResourceSkinPosition
ResourceAnimated = ref cs-u5
Dispatch = %d, 1, 1
cs-u5 = null
cs-t50 = null

[ResourceLive]
type = StructuredBuffer
stride = 40

[ResourceAnimated]

[ResourceGameVb0]

[ResourceSkinPosition]
type = Buffer
stride = 40
filename = pos.buf

[ResourceSkinBlend]
type = Buffer
stride = 32
filename = blend.buf

[ResourceSkinIB]
type = Buffer
format = DXGI_FORMAT_R%d_UINT
filename = ib.buf
''' % ('' if mode in (2, 3, 4) else '\thandling = skip\n',
      '\tResourceGameVb0 = ref vb0\n\tvb0 = ResourceSkinPosition' if mode == 3 else
      '\tResourceGameVb0 = copy vb0\n\tvb0 = ResourceSkinPosition' if mode == 4 else
      '\tvb0 = ResourceSkinPosition' if mode in (0, 2, 12, 13, 14, 15, 17, 19, 20, 21, 24, 25, 26) else animate,
      bone_commands, '' if mode == 80 else f'\tdraw = {V}, 0', '\tvb0 = ResourceGameVb0\n' if mode in (3, 4) else '\tResourceSkinCopy = copy so0\n' if mode == 12 else '',
      binding, draws, animation_inputs, animation_groups, 16 if split_draws else 32))

if bone_mode:
    with open(os.path.join(out, 'skin.ini'), 'a') as f:
        f.write('\n[ResourceBones]\nstride = 64\n')
        if bone_mode == 76:
            f.write('type = StructuredBuffer\nfilename = bones.buf\n')
        else:
            f.write('''type = RWStructuredBuffer
array = 2

[CustomShaderBones]
cs = bones.hlsl
cs-t50 = ref cs-t2
cs-u5 = ref ResourceBones
''')
            if bone_mode == 78:
                f.write('cs-t51 = ref cs-t0\n')
            f.write('Dispatch = 1, 1, 1\ncs-u5 = null\ncs-t50 = null\ncs-t51 = null\n')
            if bone_mode == 78:
                f.write('''
[CustomShaderScaleBones]
cs = scale.hlsl
cs-u5 = ref ResourceBones
Dispatch = 1, 1, 1
cs-u5 = null
''')
    if bone_mode == 78:
        with open(os.path.join(out, 'scale.hlsl'), 'w') as f:
            f.write('''RWStructuredBuffer<float4x4> Output : register(u5);
[numthreads(1, 1, 1)]
void main() { Output[0][3].x *= 0.5; }
''')
    if bone_mode != 76:
        with open(os.path.join(out, 'bones.hlsl'), 'w') as f:
            if bone_mode == 78:
                f.write('struct Vertex { float3 p; float3 n; float4 t; };\nStructuredBuffer<Vertex> Vertices : register(t51);\n')
            f.write('struct Palette { float4x4 bone; ' + ('float4x4 extra[2];' if bone_mode == 79 else '') + ' };\n')
            f.write('''StructuredBuffer<Palette> Input : register(t50);
RWStructuredBuffer<float4x4> Output : register(u5);
[numthreads(1, 1, 1)]
void main() {
    uint count, stride;
    Input.GetDimensions(count, stride);
    float4x4 bone = Input[0].bone;
''')
            delta = '-Vertices[0].p.x' if bone_mode == 78 else '0.4'
            f.write(f'    bone[3].x += count == 1 ? {delta} : -0.4;\n    Output[0] = bone;\n}}\n')

if mode == 65:
    with open(os.path.join(out, 'skin.ini'), 'a') as f:
        f.write('''
[ResourceZero]
type = Buffer
stride = 40
filename = zero.buf
''')

if mode in (17, 19, 20):
    path = os.path.join(out, 'skin.ini')
    ini = open(path).read().replace('hash = 69bfccb7', 'hash = bac59802').replace('stride = 32\nfilename = blend.buf', 'stride = 8\nfilename = blend.buf')
    open(path, 'w').write(ini)
    open(os.path.join(out, 'blend.buf'), 'wb').write(struct.pack('<II', *( (1, 0) if mode == 20 else (0, 1) )) * V)
if mode == 19:
    path = os.path.join(out, 'skin.ini')
    ini = open(path).read().replace('vb2 = ResourceSkinBlend', 'ResourceBlendCopy = copy ResourceSkinBlend\nvb2 = ResourceBlendCopy')
    open(path, 'w').write(ini + '\n[ResourceBlendCopy]\ntype = Buffer\nstride = 8\n')
# A legacy blend override skips all draws, including an unmatched IB section.
if mode == 21:
    path = os.path.join(out, 'skin.ini')
    ini = open(path).read().replace('vb2 = ResourceSkinBlend\nif DRAW_TYPE', 'handling = skip\nvb2 = ResourceSkinBlend\nif DRAW_TYPE', 1)
    ini = ini.replace('hash = 52a140fd\nhandling = skip', 'hash = 52a140fd\nmatch_index_count = 1\nhandling = skip')
    open(path, 'w').write(ini)
if mode == 12:
    ini = open(os.path.join(out, 'skin.ini')).read()
    ini = ini.replace('ib = ResourceSkinIB\n', 'ib = ResourceSkinIB\nvb0 = ResourceSkinCopy\n')
    open(os.path.join(out, 'skin.ini'), 'w').write(ini + '''
[ResourceSkinCopy]
type = Buffer
stride = 40
''')

# A dynamic UV check separates the two fixed vb2 checks in mode 91 so they
# exercise the single-command cache instead of mode 89's batch.
blend_checks = {
    89: ('vb2', 'vb1', 'vb2'),
    90: ('vb[1]', 'vb[2]'),
    91: ('vb2', 'vb[1]', 'vb2'),
}
if mode in (5, 6, 7, 8, 9, 10, 11, 16, 18, 22, 23, 82, 88) or mode in blend_checks or 27 <= mode <= 58:
    def crc32c(b):
        c = 0xffffffff
        for x in b:
            c ^= x
            for _ in range(8):
                c = (c >> 1) ^ 0x82F63B78 if c & 1 else c >> 1
        return c ^ 0xffffffff
    GAME_GX, GAME_GY = 20, 15
    GAME_VERTICES = GAME_GX * GAME_GY
    vlr = crc32c(struct.pack('<6I', GAME_VERTICES * 40, 0, 0x19, 0, 0, 0))
    blend_section = '\n[TextureOverrideSkinBlend]\nhash = 69bfccb7\n'
    ini = open(os.path.join(out, 'skin.ini')).read()
    _, rest = ini.split('[TextureOverrideSkinIB]', 1)
    open(os.path.join(out, 'skin.ini'), 'w').write(f'''[TextureOverrideSkinPosition]
hash = 0badf00d
handling = skip
vb0 = ResourceSkinPosition
{blend_section if mode == 82 else ''}vb2 = ResourceSkinBlend
draw = {V}, 0

[TextureOverrideSkinTexcoord]
hash = 0badf00e

[TextureOverrideSkinVertexLimitRaise]
hash = {vlr:08x}

[TextureOverrideSkinIB]''' + rest)

if mode == 88 or mode in blend_checks:
    uv_hash = crc32c(bytes(GAME_VERTICES * 4) + struct.pack('<6I', GAME_VERTICES * 4, 0, 1, 0, 0, 0))
    with open(os.path.join(out, 'uv.buf'), 'wb') as f:
        f.write(bytes(V * 4))
    with open(os.path.join(out, 'shifted.buf'), 'wb') as f:
        for vertex in struct.iter_unpack('<10f', pos):
            f.write(struct.pack('<10f', vertex[0] + 0.4, *vertex[1:]))
    with open(os.path.join(out, 'skin.ini'), 'w') as f:
        if mode in blend_checks:
            f.write('''[ShaderRegexSkin]
shader_model = vs_5_0
checktextureoverride = vb0
if DRAW_TYPE == 2 || DRAW_TYPE == 4
''')
            for slot in blend_checks[mode]:
                f.write(f'    checktextureoverride = {slot}\n')
            f.write('''    checktextureoverride = ib
else
    checktextureoverride = vb2
endif

''')
        f.write(f'''[Constants]
global $output

[TextureOverrideWeights]
hash = 0badf00d
handling = skip
if DRAW_TYPE == 2 || DRAW_TYPE == 4
    if @vb0 == $output
        vb0 = ResourceShifted
    endif
    vb1 = ResourceSkinUV
    vb2 = ResourceSkinBlend
    checktextureoverride = ib
elif DRAW_TYPE == 1
    $output = @so0
    vb0 = ResourceSkinPosition
    vb2 = ResourceSkinBlend
    draw = {V}, 0
endif

[TextureOverrideUV]
hash = {uv_hash:08x}
vb1 = ResourceSkinUV

[TextureOverrideOutput]
hash = {vlr:08x}
override_byte_stride = 40
override_vertex_count = {V}

[ResourceSkinUV]
type = Buffer
stride = 4
filename = uv.buf

[ResourceShifted]
type = Buffer
stride = 40
filename = shifted.buf

[TextureOverrideSkinIB]''' + rest)

if mode in (27, 28, 29):
    path = os.path.join(out, 'skin.ini')
    ini = open(path).read().replace(
        f'handling = skip\nvb0 = ResourceSkinPosition\nvb2 = ResourceSkinBlend\ndraw = {V}, 0',
        f'if DRAW_TYPE == 1\n\thandling = skip\n\tvb0 = ResourceSkinPosition\n\tvb2 = ResourceSkinBlend\n\tdraw = {V}, 0\nendif',
    )
    if mode != 29:
        ini = ini.replace('[TextureOverrideSkinVertexLimitRaise]',
                          f'[TextureOverrideSkinVertexLimitRaise]\noverride_byte_stride = 40\noverride_vertex_count = {V}')
    if mode == 27:
        ini = ini.replace('[TextureOverrideSkinPosition]', '[TextureOverrideSkinPositionVB]')
        ini = ini.replace('[TextureOverrideSkinTexcoord]', '[TextureOverrideSkinTexcoordVB]')
    else:
        ini = ini.replace('[TextureOverrideSkinPosition]', '[TextureOverrideSkinPosVB]')
        ini = ini.replace('[TextureOverrideSkinTexcoord]', '[TextureOverrideSkinCoordinates]')
        ini = ini.replace('[TextureOverrideSkinVertexLimitRaise]', '[TextureOverrideSkinCapacity]')
        ini = ini.replace('[TextureOverrideSkinIB]', '[TextureOverrideSkinTriangles]')
    if candidate_fanout:
        ini += ''.join(f'\n[TextureOverrideProbeIB{i}]\nhash = {0xed100000 + i:08x}\nib = ResourceSkinIB\n' for i in range(128))
        ini += ''.join(f'\n[TextureOverrideProbeOutput{i}]\nhash = {0xed200000 + i:08x}\n' for i in range(512))
        ini += '''
[ShaderRegexHideSecondMesh]
shader_model = vs_5_0
dx12_match_cb0_size = 16
handling = skip
'''
    open(path, 'w').write(ini)

if 30 <= mode <= 35 or mode == 47:
    path = os.path.join(out, 'skin.ini')
    ini = open(path).read()
    if mode == 30:
        ini += '''
[Constants]
global $secondary_enabled = 0

[TextureOverrideOtherTriangles]
hash = 7d729c84
if $secondary_enabled
	ib = ResourceSkinIB
endif
'''
    if mode == 31:
        ini += '''
[TextureOverrideOtherTriangles]
hash = 7d729c84
match_first_index = 9
ib = ResourceSkinIB
'''
    if mode in (32, 47):
        ini += '''
[TextureOverrideOtherPosition]
hash = 0badf0ff
handling = skip
vb0 = ResourceOtherPosition
vb2 = ResourceSkinBlend
draw = 200, 0

[ResourceOtherPosition]
type = Buffer
stride = 40
filename = other-pos.buf
'''
        open(os.path.join(out, 'other-pos.buf'), 'wb').write(pos[:200 * 40])
    if mode == 33:
        ini += '''
[TextureOverrideOtherCapacity]
hash = 0badf0ff
override_vertex_count = 777
override_byte_stride = 40
'''
    if mode == 34:
        ini = ini.replace(f'vb2 = ResourceSkinBlend\ndraw = {V}, 0', f'run = CommandListSkinWeights\ndraw = {V}, 0')
        ini += '\n[CommandListSkinWeights]\nvb2 = ResourceSkinBlend\n'
    if mode == 35:
        ini = ini.replace('vb0 = ResourceSkinPosition\nvb2', '''if DRAW_TYPE == 1
	vb0 = ResourceSkinPosition
else
	vb0 = ResourceOtherPosition
endif
vb2''', 1)
        ini += '\n[ResourceOtherPosition]\ntype = Buffer\nstride = 40\nfilename = pos.buf\n'
    open(path, 'w').write(ini)

if mode in (36, 37, 47, 52):
    path = os.path.join(out, 'skin.ini')
    uv_hash = crc32c(bytes(GAME_VERTICES * 4) + struct.pack('<6I', GAME_VERTICES * 4, 0, 1, 0, 0, 0))
    ini = open(path).read().replace(f'''[TextureOverrideSkinIB]
hash = 52a140fd
handling = skip
ib = ResourceSkinIB
drawindexed = {count}, 0, 0

''', '')
    uv_slot = 'vb[$uv_slot]' if mode == 52 else 'vb1'
    ini = ini.replace('[TextureOverrideSkinPosition]', '[TextureOverrideSkinPosVB]')
    ini = ini.replace('[TextureOverrideSkinTexcoord]\nhash = 0badf00e', f'''[TextureOverrideSkinCoordinates]
hash = {uv_hash:08x}
if DRAW_TYPE == {2 if mode == 37 else 4}
	{uv_slot} = ResourceSkinUV
	handling = skip
	ib = ResourceSkinIB
	drawindexed = {count}, 0, 0
endif''')
    if mode == 52:
        ini = '[Constants]\nglobal $uv_slot = 1\n\n' + ini
    ini += '\n[ResourceSkinUV]\ntype = Buffer\nstride = 4\nfilename = uv.buf\n'
    open(os.path.join(out, 'uv.buf'), 'wb').write(bytes((V + (mode == 47)) * 4))
    open(path, 'w').write(ini)

if 43 <= mode <= 46:
    path = os.path.join(out, 'skin.ini')
    ini = open(path).read()
    if mode == 43:
        overlay = os.path.join(out, 'overlay')
        os.makedirs(overlay, exist_ok=True)
        overlay_positions = bytearray(pos)
        for offset in range(4, len(overlay_positions), 40):
            y, = struct.unpack_from('<f', overlay_positions, offset)
            struct.pack_into('<f', overlay_positions, offset, y + 0.5)
        open(os.path.join(overlay, 'pos.buf'), 'wb').write(overlay_positions)
        open(os.path.join(overlay, 'ib.buf'), 'wb').write(ib)
        ini += f'''
[TextureOverrideDecoration]
hash = 7d729c84
ResourceOriginalIB = ref ib
ResourceOriginalVB = ref vb0
vb0 = ResourceDecorationPosition
ib = ResourceDecorationIB
drawindexed = {count}, 0, 0
vb0 = ref ResourceOriginalVB
ib = ref ResourceOriginalIB

[ResourceOriginalIB]

[ResourceOriginalVB]

[ResourceDecorationPosition]
type = Buffer
stride = 40
filename = overlay/pos.buf

[ResourceDecorationIB]
type = Buffer
format = DXGI_FORMAT_R32_UINT
filename = overlay/ib.buf
'''
    if mode == 44:
        ini = ini.replace(f'ib = ResourceSkinIB\ndrawindexed = {count}, 0, 0',
                          f'post ib = ResourceSkinIB\npost drawindexed = {count}, 0, 0')
    if mode == 45:
        ini = ini.replace(f'hash = {vlr:08x}', f'hash = {vlr:08x}\noverride_vertex_count = {V + 100}\noverride_byte_stride = 40')
    if mode == 46:
        namespace = 'namespace = SkinPack\n\n'
        output = f'[TextureOverrideSkinVertexLimitRaise]\nhash = {vlr:08x}\n\n'
        open(os.path.join(out, 'capacity.ini'), 'w').write(namespace + output)
        ini = namespace + ini.replace(output, '')
    open(path, 'w').write(ini)

if 38 <= mode <= 42:
    path = os.path.join(out, 'skin.ini')
    ini = open(path).read()
    draw = f'handling = skip\nib = ResourceSkinIB\ndrawindexed = {count}, 0, 0'
    if mode == 38:
        ini = ini.replace(draw, f'if FIRST_INSTANCE == 0\n{draw}\nendif')
    if mode == 39:
        ini += '''
[TextureOverrideOtherTriangles]
hash = 7d729c84
ResourceOriginalIB = ref ib
ib = ResourceSkinIB
ib = ref ResourceOriginalIB

[ResourceOriginalIB]
'''
    if mode == 40:
        os.makedirs(os.path.join(out, 'indices'), exist_ok=True)
        os.replace(os.path.join(out, 'ib.buf'), os.path.join(out, 'indices', 'ib.buf'))
        ini = ini.replace('filename = ib.buf', 'filename = indices/ib.buf')
    if mode == 41:
        ini = ini.replace(f'hash = {vlr:08x}', f'hash = {vlr:08x}\nmatch_priority = 1')
    if mode == 42:
        ini = ini.replace(draw, f'ResourceOriginalIB = ref ib\n{draw}\nib = ref ResourceOriginalIB')
        ini += '\n[ResourceOriginalIB]\n'
    open(path, 'w').write(ini)

if mode in (48, 49, 50, 51, 53, 54, 55, 57):
    path = os.path.join(out, 'skin.ini')
    ini = open(path).read()
    if mode in (48, 54, 55, 57):
        ini = ini.replace(f'hash = 0badf00d\nhandling', 'hash = 0badf00d\nif DRAW_TYPE == 1\n$unrelated_mesh_active = 1\nhandling')
        ini = ini.replace(f'draw = {V}, 0\n\n[TextureOverrideSkinTexcoord]', f'draw = {V}, 0\nendif\n\n[TextureOverrideSkinTexcoord]')
        if mode in (48, 55):
            ini = ini.replace(f'ib = ResourceSkinIB\ndrawindexed = {count}, 0, 0',
                              f'if $unrelated_mesh_active == 0 || !$direct_enabled\nib = ResourceSkinIB\ndrawindexed = {count}, 0, 0\nendif')
        ini = f'[Constants]\nglobal $unrelated_mesh_active = 0\nglobal $direct_enabled = {int(mode == 48)}\n\n' + ini
        if mode == 55:
            ini = ini.replace('[Constants]\n', '[Constants]\nglobal $frames_drawn = 0\n', 1)
            ini += '''
[Present]
$frames_drawn = $frames_drawn + 1
$unrelated_mesh_active = 0
if $frames_drawn >= 20
	$direct_enabled = 1
endif
'''
        exact_positions = bytearray(pos)
        for offset in range(0, len(exact_positions), 40):
            x, = struct.unpack_from('<f', exact_positions, offset)
            struct.pack_into('<f', exact_positions, offset, x + 0.4)
        open(os.path.join(out, 'exact.buf'), 'wb').write(exact_positions)
        ini += f'''
[TextureOverrideDirectSkin]
hash = 69bfccb7
if DRAW_TYPE == 1 && $direct_enabled
	handling = skip
	vb0 = ResourceExactPosition
	vb2 = ResourceSkinBlend
	draw = {V}, 0
endif

[ResourceExactPosition]
type = Buffer
stride = 40
filename = exact.buf
'''
    if mode == 49:
        ini = ini.replace(f'draw = {V}, 0', f'drawinstanced = {V}, 1, 0, 0')
    if mode == 50:
        native_positions = bytearray()
        native_indices = []
        for y in range(GAME_GY):
            for x in range(GAME_GX):
                native_positions += struct.pack('<10f', 0.1 + 0.4 * x / (GAME_GX - 1), -0.2 + 0.4 * y / (GAME_GY - 1), 0.5,
                                                0, 0, 1, 1, 0, 0, 1)
        for y in range(GAME_GY - 1):
            for x in range(GAME_GX - 1):
                a = y * GAME_GX + x
                native_indices.extend([a, a + 1, a + GAME_GX, a + 1, a + GAME_GX + 1, a + GAME_GX])
        open(os.path.join(out, 'pos.buf'), 'wb').write(native_positions)
        open(os.path.join(out, 'ib.buf'), 'wb').write(struct.pack(f'<{len(native_indices)}I', *native_indices))
        ini = ini.replace(f'vb2 = ResourceSkinBlend\ndraw = {V}, 0', f'draw = {GAME_VERTICES}, 0')
        ini = ini.replace(f'drawindexed = {count}, 0, 0', f'drawindexed = {len(native_indices)}, 0, 0')
    if mode == 51:
        ini = ini.replace('ib = ResourceSkinIB', 'ResourceDrawIB = ref ResourceSkinIB\nib = ref ResourceDrawIB')
        ini += '\n[ResourceDrawIB]\n'
    if mode == 53:
        ini = ini.replace(f'hash = {vlr:08x}', f'hash = {vlr:08x}\noverride_vertex_count = {V // 2}\noverride_byte_stride = 80\nuav_byte_stride = 40')
    open(path, 'w').write(ini)

if 56 <= mode <= 58:
    path = os.path.join(out, 'skin.ini')
    ini = open(path).read()
    if mode == 56:
        ini = '[Constants]\nglobal $frames_drawn = 0\n\n' + ini
        draw = f'handling = skip\nib = ResourceSkinIB\ndrawindexed = {count}, 0, 0'
        ini = ini.replace(draw, f'if $frames_drawn >= 75\n{draw}\nendif')
        ini += '\n[Present]\n$frames_drawn = $frames_drawn + 1\n'
    if mode == 57:
        importer = os.path.join(os.path.dirname(__file__), '../dx12/case/Mods/harness.ini')
        constants, commands = open(importer).read().split('[ShaderRegexEnableTextureOverrides]', 1)
        ini = ini.replace('[Constants]', constants + 'global $during_skin_check = 0', 1)
        ini = ini.replace('if DRAW_TYPE == 1\n$unrelated_mesh_active', 'if DRAW_TYPE == 1 && $during_skin_check\n$unrelated_mesh_active', 1)
        check = 'elif $type == 1 || $type == 3\n\t\t\tCheckTextureOverride = vb0'
        commands = commands.replace(check, '''elif $type == 1 || $type == 3
			$during_skin_check = 1
			CheckTextureOverride = vb0
			$during_skin_check = 0''')
        ini += '\n[ShaderRegexEnableTextureOverrides]' + commands
    if mode == 58:
        ini = ini.replace('ib = ResourceSkinIB', 'this = ref ResourceSkinIB')
    open(path, 'w').write(ini)

if mode == 59:
    path = os.path.join(out, 'skin.ini')
    with open(path) as stream:
        ini = stream.read()
    with open(path, 'w') as stream:
        stream.write(ini.replace(f'ib = ResourceSkinIB\ndrawindexed = {count}, 0, 0', f'''ResourceCapturedVertices = copy vb0
ResourceCapturedConstants = copy vs-cb0 unless_null

[TextureOverrideSecondIB]
hash = 7d729c84
handling = skip
ib = ResourceSkinIB
vb0 = ResourceCapturedVertices
ResourceSecondConstants = ref vs-cb0
vs-cb0 = ResourceCapturedConstants
run = CustomShaderCapturedDraw
vs-cb0 = ref ResourceSecondConstants

[CustomShaderCapturedDraw]
vs = captured.hlsl
drawindexed = {count}, 0, 0

[ResourceCapturedVertices]

[ResourceCapturedConstants]

[ResourceSecondConstants]'''))
    with open(os.path.join(out, 'captured.hlsl'), 'w') as stream:
        stream.write('''cbuffer Place : register(b0) { float4 place; };
float4 main(float3 position : POSITION) : SV_Position {
    return float4(place.w == 1.0 ? position : float3(2.0, 2.0, 0.5), 1.0);
}
''')

if mode in (24, 25, 26):
    path = os.path.join(out, 'skin.ini')
    ini = open(path).read().replace('ib = ResourceSkinIB\n', '''ib = ResourceSkinIB
ResourceGameVb0 = ref vb0
run = CustomShaderPhysicsSim
run = CustomShaderPhysicsApply
vb0 = ResourcePhysicsVertices
''')
    capture = {
        24: 'cs-t24 = vb0',
        25: 'ResourceSkinCopy = copy vb0\ncs-t24 = ResourceSkinCopy',
        26: 'cs-t24 = ref vb0',
    }[mode]
    open(path, 'w').write(ini + f'''
[CustomShaderPhysicsSim]
cs = physics_sim.hlsl
vb0 = ResourceGameVb0
{capture}
cs-cb1 = vs-cb0
cs-u7 = ResourcePhysicsState
Dispatch = 1, 1, 1
cs-u7 = null

[CustomShaderPhysicsApply]
cs = physics_apply.hlsl
vb0 = ResourceGameVb0
ResourcePhysicsVertices = vb0
{capture}
cs-t7 = ResourcePhysicsState
cs-u5 = copy ResourcePhysicsVertices
Dispatch = {(V + 63) // 64}, 1, 1
vb0 = null
ResourcePhysicsVertices = copy cs-u5
cs-u5 = null
cs-t7 = null

[ResourcePhysicsVertices]
type = Buffer
stride = 40

[ResourcePhysicsState]
type = StructuredBuffer
stride = 4
array = 1

[ResourceSkinCopy]
type = StructuredBuffer
stride = 40
''')
    vertex = 'struct Vertex { float3 position; float3 normal; float4 tangent; };\n'
    open(os.path.join(out, 'physics_sim.hlsl'), 'w').write(vertex + '''
StructuredBuffer<Vertex> Live : register(t24);
RWStructuredBuffer<float> State : register(u7);
cbuffer Game : register(b1) { float4 place; };
[numthreads(1, 1, 1)]
void main() {
    uint count, stride;
    Live.GetDimensions(count, stride);
    State[0] = count == 900 && stride == 40 && place.w == 1.0 ? Live[899].position.y - 0.2 : -2.0;
}
''')
    open(os.path.join(out, 'physics_apply.hlsl'), 'w').write(vertex + '''
StructuredBuffer<Vertex> Live : register(t24);
StructuredBuffer<float> State : register(t7);
RWStructuredBuffer<Vertex> Output : register(u5);
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= 900) return;
    uint count, stride;
    Live.GetDimensions(count, stride);
    Vertex v = Output[id.x];
    if (count == 900 && stride == 40 && abs(Live[899].position.y - State[0] - 0.2) < 0.01) {
        v.position.x += 0.4;
        v.position.y += State[0] - (Live[0].position.y + 0.2);
    } else {
        v.position = float3(2, 2, 0.5);
    }
    Output[id.x] = v;
}
''')

if mode in (22, 82):
    path = os.path.join(out, 'skin.ini')
    ini = open(path).read()
    if mode == 22:
        ini += blend_section
    for suffix, number, role in (
        ('VertexLimitRaise', '039', 'output'),
        ('Position', '001', 'position'),
        ('Blend', '105', 'blend'),
        ('Texcoord', '208', 'texcoord'),
        ('IB', '005', 'index'),
    ):
        ini = ini.replace(f'[TextureOverrideSkin{suffix}]',
                          f'[TextureOverride{number}]\ndx12_skin_group = Body\ndx12_skin_role = {role}')
    open(path, 'w').write('namespace = NumberedMesh\n\n' + ini)

if mode == 23:
    path = os.path.join(out, 'skin.ini')
    ini = open(path).read().replace('vb2 = ResourceSkinBlend', 'vb2 = ref ResourceSkinBlend')
    ini = ini.replace('[TextureOverrideSkinPosition]', '[TextureOverride038]')
    ini = ini.replace('[TextureOverrideSkinTexcoord]', '[TextureOverride040]\nvb1 = ref ResourceTexcoord')
    ini = ini.replace('[TextureOverrideSkinVertexLimitRaise]', f'[TextureOverride037]\noverride_byte_stride = 40\noverride_vertex_count = {V}')
    ini = ini.replace('[TextureOverrideSkinIB]', '[TextureOverride044]')
    if retry_pending_skin_draw:
        draw = f'drawindexed = {count}, 0, 0'
        ini = ini.replace(draw, f'{draw}\nvb0 = ResourceSkinPosition\nib = ResourceSkinIB\n{draw}', 1)
    if decoration_with_pending_skin:
        decoration = bytearray(pos)
        for offset in range(4, len(decoration), 40):
            y, = struct.unpack_from('<f', decoration, offset)
            struct.pack_into('<f', decoration, offset, y + 0.8)
        with open(os.path.join(out, 'decoration.buf'), 'wb') as file:
            file.write(decoration)
        index_binding = '    ib = ResourceSkinIB\n' if decoration_rebinds_ib else ''
        ini += f'''
[ShaderRegexDecoration]
shader_model = vs_5_0
post run = CommandListDecoration

[CommandListDecoration]
if DRAW_TYPE == 4
    vb0 = ResourceDecoration
{index_binding}    drawindexed = {count}, 0, 0
endif

[ResourceDecoration]
type = Buffer
stride = 40
filename = decoration.buf
'''
    if nonindexed_caller:
        ini += '''
[ShaderRegexCheckIB]
shader_model = vs_5_0
if DRAW_TYPE == 3
    checktextureoverride = ib
endif
'''
    open(path, 'w').write(ini + '''
[TextureOverride039]
hash = 69bfccb7

[ResourceTexcoord]
type = Buffer
stride = 20
''')

if mode == 16:
    with open(os.path.join(out, 'skin.ini'), 'a') as f:
        f.write('''
[TextureOverrideSkinBlend]
hash = deadbeef
''')

if mode == 18:
    path = os.path.join(out, 'skin.ini')
    ini = open(path).read().replace('hash = %08x' % vlr, 'hash = %08x' % crc32c(struct.pack('<6I', (GAME_VERTICES + 1) * 40, 0, 0x19, 0, 0, 0)))
    open(path, 'w').write(ini + '\n[TextureOverrideSkinBlend]\nhash = 69bfccb7\n')
if mode == 6:
    open(os.path.join(out, 'other.ini'), 'w').write('''[TextureOverrideOtherPosition]
hash = 0badf0ff
handling = skip

[TextureOverrideOtherVertexLimitRaise]
hash = %08x
''' % vlr)

if mode in (13, 14, 15):
    open(os.path.join(out, 'tint.hlsl'), 'w').write('''Texture1D<float4> IniParams : register(t120);
cbuffer Tint : register(b13) { float4 tint; };
#ifdef VERTEX_SHADER
float4 main(float3 p : POSITION) : SV_Position { return float4(p, 1); }
#else
float4 main() : SV_Target0 {
	bool ok = abs(IniParams.Load(int2(150, 0)).x - 0.25) < 0.01 && abs(tint.y - 0.75) < 0.01;
	return ok ? float4(0.1, 0.9, 0.1, 1) : float4(0.9, 0.1, 0.9, 1);
}
#endif
''')
    ini = open(os.path.join(out, 'skin.ini')).read()
    ini = ini.replace('drawindexed = %d, 0, 0\n' % count, 'x150 = 0.25\nrun = CustomShaderTint\n')
    open(os.path.join(out, 'skin.ini'), 'w').write(ini + '''
[CustomShaderTint]
vs = tint.hlsl
ps = tint.hlsl
ps-cb13 = ResourceTint
drawindexed = %d, 0, 0

[ResourceTint]
type = Buffer
format = R32G32B32A32_FLOAT
data = 0 0.75 0 0
''' % count)

    if mode == 14:
        path = os.path.join(out, 'tint.hlsl')
        shader = open(path).read().replace('float4 tint;', 'float4 tint[32];')
        shader = shader.replace('abs(tint.y - 0.75) < 0.01', 'abs(tint[0].y - 0.75) < 0.01 && tint[16].y == 0')
        open(path, 'w').write(shader)
        path = os.path.join(out, 'skin.ini')
        ini = open(path).read().replace('ps-cb13 = ResourceTint', 'ps-cb13 = ref vs-cb0->Region(256, 256)')
        open(path, 'w').write(ini)
    elif mode == 15:
        path = os.path.join(out, 'tint.hlsl')
        shader = open(path).read().replace('cbuffer Tint', 'StructuredBuffer<float4> Missing : register(t0);\ncbuffer Tint')
        shader = shader.replace('bool ok = ', 'bool ok = all(Missing[0] == 0) && ')
        open(path, 'w').write(shader)
        path = os.path.join(out, 'skin.ini')
        ini = open(path).read().replace('ps-cb13 = ResourceTint', '''ps-cb13 = ResourceTint
ps-t0 = null
ResourceSaved = ref ps-t0
ps-t0 = ref ResourceSaved''')
        open(path, 'w').write(ini + '\n[ResourceSaved]\n')
