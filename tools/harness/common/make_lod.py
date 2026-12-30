from pathlib import Path
import struct
import sys

from lod_cache import crc32c


def buffer_hash(data, bind=1):
    desc = b''
    if sys.argv[2] in ('dx11', 'dx12'):
        desc = struct.pack('<6I', len(data), int(sys.argv[2] == 'dx11'), bind, 0, 0, 0)
    return f'{crc32c(data + desc):08x}'


folder = Path(sys.argv[1]) / 'Mods'
folder.mkdir(exist_ok=True)
positions = struct.pack('<12f', -.5, -.5, .5, .5, -.5, .5, .5, .5, .5, -.5, .5, .5)
uv = bytes(16)
weights = struct.pack('<4f4I', .75, .25, 0, 0, 0, 1, 0, 0) * 4
replacement = struct.pack('<4f4I', .25, .75, 0, 0, 0, 1, 0, 0) * 4
mode = sys.argv[3] if len(sys.argv) > 3 else 'direct'
base = 3 if 'shifted' in sys.argv[4:] else 0
level = '' if base else 'lod_level = 1'
poses = mode in ('poses', 'diverged', 'ambiguous')
if mode in ('remap', 'missing') or poses:
    replacement = struct.pack('<4f4I', .25, .75, 0, 0, 1, 2, 0, 0) * 4
    if sys.argv[2] == 'dx11':
        replacement = replacement[:64] + struct.pack('<2f', .5, .5) + replacement[72:]
    table = struct.pack('<3H', 0, 0, 1)
    (folder / 'bones.buf').write_bytes(table[:4] if mode == 'missing' else table)
indices = struct.pack('<6H', 0, 1, 2, 0, 2, 3)
if 'padded' in sys.argv[4:]:
    positions += positions[:12] * 2
    uv += bytes(8)
    weights += weights[:64]
    replacement += replacement[:64]
if mode in ('packed', 'unrelated', 'uniform', 'changed_source', 'rival'):
    positions = b''.join(struct.pack('<4f', *p, 0) for p in struct.iter_unpack('<3f', positions))
    positions += b''.join(struct.pack('<4f', i / 100, .5, .5, 0) for i in range(36))
    weights = struct.pack('<3f', .75, .25, 0) * 40
    near = indices + struct.pack('<36H', *range(4, 40))
    first = struct.pack('<6H', 1, 2, 0, 0, 2, 3) if mode == 'uniform' else indices
    far = first + struct.pack('<36H', *reversed(range(4, 40)))
    uv = struct.pack('<2f', 1, 1) * 40 if mode == 'unrelated' else bytes(320)
    original_uv = bytes(320 if mode == 'uniform' else 480)
    if mode == 'changed_source':
        original_uv = struct.pack('<3f', 1, 1, 0) * 40
    observed = near
    if mode == 'rival':
        observed = struct.pack('<3H', 1, 2, 0) + near[6:]
    lower = b''.join(struct.pack('<4f', x, y + 2.5e-7, z, w) for x, y, z, w in struct.iter_unpack('<4f', positions))
    (folder / 'streams.buf').write_bytes(positions + original_uv + weights + observed + lower + uv + weights + far)
    (folder / 'Position.buf').write_bytes(positions)
    (folder / 'UV.buf').write_bytes(uv)
    (folder / 'Weights.buf').write_bytes(struct.pack('<3f', .25, .75, 0) * 40)
    post = 'post $enabled = 1 - $lod_level' if sys.argv[2] == 'dx11' else ''
    models = ''.join(f'''[TextureOverrideModel{i}]
hash = {buffer_hash(data, 2)}
match_index_count = 42
$detected = 1
$lod_level = 0
if $enabled
    handling = skip
    run = CommandListModel
endif
{post}
''' for i, data in enumerate(dict.fromkeys((near, observed))))
    (folder / 'test.ini').write_text(f'''namespace = Packed
[Constants]
global $detected = 0
global $lod_level = 0
global $enabled = 1

[TextureOverrideObserver]
hash = {buffer_hash(near, 2)}
match_index_count = 42
match_priority = -100
$detected = 1

[ShaderRegexInputs]
shader_model = vs_4_0 vs_4_1 vs_5_0 vs_5_1
checktextureoverride = ib

{models}
[CommandListModel]
if $lod_level == 0
    vb0 = ref ResourcePosition
elif $lod_level == 1
    vb0 = ref ResourcePosition
    vb1 = ref ResourceUV
    vb2 = ref ResourceWeights
endif
drawindexedinstanced = 42, 1, 0, 0, 0

[ResourcePosition]
type = Buffer
stride = 16
filename = Position.buf

[ResourceUV]
type = Buffer
stride = 8
filename = UV.buf

[ResourceWeights]
type = Buffer
stride = 12
filename = Weights.buf
''')
    sys.exit(0)
if mode in ('automatic', 'sparse', 'skin'):
    positions += b''.join(struct.pack('<3f', i / 100, .5, .5) for i in range(36))
    uv = bytes(160)
    weights *= 10
    if mode == 'sparse':
        replacement = struct.pack('<4f4I', .125, .375, .5, 0, 0, 1, 2, 0) * 4
    replacement += weights[len(replacement):]
    if mode == 'skin':
        positions = b''.join(struct.pack('<4f', *p, 0) for p in struct.iter_unpack('<3f', positions))
    (folder / 'streams.buf').write_bytes(positions + uv + weights + indices)
    with (folder / 'test.ini').open('w') as ini:
        partial = sys.argv[2] == 'dx11' and mode != 'skin'
        guarded = mode == 'skin' and 'guarded' in sys.argv[4:]
        separate_uv = mode == 'skin' and 'separate-uv' in sys.argv[4:]
        if separate_uv:
            uv = struct.pack('<f', .25) * 40
        if partial or guarded:
            ini.write('[Constants]\nglobal $ready = 0\n')
        ini.write('[ShaderRegexInputs]\nshader_model = vs_4_0 vs_4_1 vs_5_0 vs_5_1\n')
        for slot in ('vb0', 'vb1', 'vb2', 'ib'):
            if partial and slot == 'vb1':
                ini.write('if $ready\n    checktextureoverride = vb1\nendif\n$ready = 1\n')
            else:
                ini.write(f'checktextureoverride = {slot}\n')
        for i, (name, data, stride) in enumerate([
            ('Position', positions, 16 if mode == 'skin' else 12), ('UV', uv, 4), ('Weights', replacement, 32),
            ('Index', struct.pack('<6H', 0, 1, 2, 0, 2, 39), 0),
        ]):
            (folder / f'{name}.buf').write_bytes(data)
            ini.write(f'\n[Resource{name}]\ntype = Buffer\nfilename = {name}.buf\n')
            ini.write(f'stride = {stride}\n' if stride else 'format = R16_UINT\n')
            ini.write(f'\n[TextureOverride{name}]\nhash = 0badf00{i}\n')
            if separate_uv and i == 0:
                ini.write('vb0 = ResourcePosition\n\n[TextureOverrideOutput]\nhash = 0badf004\n')
            if mode == 'skin' and i == 0:
                ini.write('override_byte_stride = 16\noverride_vertex_count = 40\n')
            elif separate_uv and i == 2:
                ini.write('handling = skip\nvb1 = ResourceWeights\ndraw = 40, 0\n')
            elif mode == 'skin' and i == 2:
                ini.write('handling = skip\nvb2 = ResourceWeights\nif DRAW_TYPE == 1\n    vb0 = ResourcePosition\n    draw = 40, 0\nendif\n')
            elif guarded and i == 1:
                ini.write('vb1 = ResourceUV\n$ready = 1\n')
            elif stride:
                ini.write(f'vb{i} = Resource{name}\n')
            else:
                ini.write('handling = skip\nib = ResourceIndex\n')
                ini.write('if $ready\n    drawindexed = 6, 0, 0\nendif\n' if guarded else 'drawindexed = 6, 0, 0\n')
    sys.exit(0)
if mode == 'chain':
    indices = indices[:6] + struct.pack('<3H', 0, 2, 1) + indices[6:]
(folder / 'streams.buf').write_bytes(positions + uv + weights + indices)
(folder / 'original.buf').write_bytes(weights)
(folder / 'replacement.buf').write_bytes(replacement)
with (folder / 'test.ini').open('w') as ini:
    ini.write(f'''[ShaderRegexInputs]
shader_model = vs_4_0 vs_4_1 vs_5_0 vs_5_1
checktextureoverride = vb{base + 2}
checktextureoverride = ib

[ResourceOriginal]
type = Buffer
stride = 32
filename = original.buf

[ResourceReplacement]
type = Buffer
stride = 32
filename = replacement.buf
''')
    parts = [indices[:6], indices[6:]] if mode == 'parts' else [indices]
    for role, key in [('position', buffer_hash(positions)), ('texcoord', buffer_hash(uv)), ('blend', '0bad1000')]:
        ini.write(f'''
[TextureOverride{role}]
hash = {key}
lod_group = Test
lod_role = {role}
{level}
''')
        if role == 'blend':
            ini.write(f'lod_reference = ResourceOriginal\nvb{base + 2} = ResourceReplacement\n')
        elif base:
            ini.write(f'lod_slot = {base + int(role == "texcoord")}\n')
    if mode in ('remap', 'missing'):
        ini.write('lod_bone_map = ResourceBones\n\n[ResourceBones]\ntype = Buffer\nformat = R16_UINT\nfilename = bones.buf\n')
    if poses:
        ini.write('lod_source_poses = ResourceSource0 ResourceSource1 ResourceSource2\n')
        ini.write('lod_target_poses = ResourceTarget0 ResourceTarget1 ResourceTarget2\n')
        for frame in range(3):
            def transform(x):
                return struct.pack('<12f', 1, 0, 0, x, 0, 1, 0, 0, 0, 0, 1, 0)
            a = transform(frame)
            b = transform(-frame)
            source = transform(42) + a + b
            target = a + (transform(3) if mode == 'diverged' and frame == 2 else b)
            if mode == 'ambiguous':
                target += a if frame < 2 else transform(20)
            for side, data in [('Source', source), ('Target', target)]:
                name = f'{side}{frame}'
                (folder / f'{name}.buf').write_bytes(data)
                ini.write(f'\n[Resource{name}]\ntype = Buffer\nstride = 48\nfilename = {name}.buf\n')
    if mode == 'parts':
        ini.write('lod_source_parts = ResourceFull\nlod_target_parts = ResourceA ResourceB\n')
        for name, data in zip(('Full', 'A', 'B'), [indices] + parts):
            (folder / f'{name}.buf').write_bytes(data)
            ini.write(f'\n[Resource{name}]\ntype = Buffer\nformat = R16_UINT\nfilename = {name}.buf\n')
    for number, part in enumerate(parts):
        ini.write(f'''
[TextureOverrideIndex{number}]
hash = {buffer_hash(part, 2)}
lod_group = Test
lod_role = index
{level}
match_index_count = {len(part) // 2}
''')
