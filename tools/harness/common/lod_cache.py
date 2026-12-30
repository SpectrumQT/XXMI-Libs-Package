"""Read direct and component LOD records in the v2 shader cache."""

import struct


HEADER = struct.Struct('<4Q2I4s5I')
RECORD = struct.Struct('<QQ20I')
COMPONENT = struct.Struct('<24I')
BACKENDS = ('dx11', 'dx12', 'vulkan')


def crc32c(data):
    value = 0xffffffff
    for byte in data:
        value ^= byte
        for _ in range(8):
            value = (value >> 1) ^ (0x82f63b78 if value & 1 else 0)
    return value ^ 0xffffffff


def index_range(fields):
    key, first, count, instances, width, data = fields
    if not key or first or not count or count % 3 or width not in (2, 4) or not data:
        raise ValueError('Invalid index range')
    return {'hash': f'{key:08x}', 'count': count, 'instances': instances, 'width': width,
            'data_hash': f'{data:08x}'}


def read_mappings(path):
    with path.open('rb') as stream:
        blob = stream.read(HEADER.size + 8 * RECORD.size + 1)
    if len(blob) != HEADER.size + 8 * RECORD.size:
        raise ValueError('Unexpected LOD cache size')
    key, environment, config, variant, schema, size, magic, version, kind, groups, length, checksum = HEADER.unpack_from(blob)
    if schema not in (3, 4, 5) or (magic, version, kind, groups, length) != (b'XSHC', 2, 9, 0, 8 * RECORD.size):
        raise ValueError('Unsupported LOD cache format')
    if crc32c(blob[:HEADER.size - 4] + blob[HEADER.size:]) != checksum:
        raise ValueError('Invalid LOD checksum')
    if schema >= 4:
        if (not 0 < key <= 0xffffffff or not 0 < size <= 1000000 or size % 3
                or (config, variant) not in ((0, 0), (8, 4), (8, 12))):
            raise ValueError('Invalid component layout')
        layout = {'index': f'{key:08x}', 'index_count': size, 'slots': [0, 1, 2],
                  'replacement_strides': [16, config, variant] if config else None}
    else:
        slots = [(variant >> bit) & 255 for bit in (32, 40, 48)]
        if len(set(slots)) != 3 or max(slots) >= 32 or not size or size % 32:
            raise ValueError('Invalid source layout')
        layout = {'position': f'{key >> 32:08x}', 'uv': f'{key & 0xffffffff:08x}',
                  'blend': f'{config:08x}', 'vertices': size // 32, 'slots': slots}
    levels = []
    codec = COMPONENT if schema == 5 else RECORD
    for record in codec.iter_unpack(blob[HEADER.size:]):
        if not any(record):
            continue
        if schema == 5:
            source, target = index_range(record[:6]), index_range(record[10:16])
            fingerprint, source_uv, source_blend, source_size = record[6:10]
            backend, position, blend_stride, target_size, points, total, exclusive, matching = record[16:]
            stride, uv_stride = 16, 8
            if (not fingerprint or source_uv not in (8, 12) or source_blend not in (4, 12)
                    or source_size % source_blend or source_size // source_blend > min(65536, size + 3)
                    or not 32 <= exclusive <= points <= source_size // source_blend
                    or exclusive > total or matching > exclusive
                    or (2 * exclusive < total and (4 * exclusive < total or 2 * matching < exclusive))):
                raise ValueError('Invalid component evidence')
            details = {'source_streams': {'geometry': f'{fingerprint:08x}', 'strides': [16, source_uv, source_blend],
                                          'vertices': source_size // source_blend},
                       'evidence': {'source_points': points, 'target_points': total,
                                    'exclusive': exclusive, 'matching_weights': matching}}
        else:
            shader, pixel_shader = record[:2]
            source, target = index_range(record[2:8]), index_range(record[8:14])
            stride, uv_stride, blend_stride, backend, position, uv, weights, target_size = record[14:]
            details = {'shader': f'{shader:016x}', 'pixel_shader': f'{pixel_shader:016x}'}
        if backend >= len(BACKENDS) or source['hash'] == target['hash']:
            raise ValueError('Invalid LOD relationship')
        if schema >= 4:
            if (source['hash'] != layout['index'] or source['count'] != size or target['count'] > size or not position
                    or stride != 16 or uv_stride != 8 or blend_stride not in (4, 12)
                    or (variant and blend_stride != variant) or target_size % blend_stride
                    or not 32 <= target_size // blend_stride <= min(65536, target['count'] + 3)
                    or (schema == 5 and total > target_size // blend_stride)):
                raise ValueError('Invalid component relationship')
            streams = {'geometry': f'{position:08x}', 'vertices': target_size // blend_stride}
        else:
            if (record[2] != variant & 0xffffffff or source['count'] <= target['count']
                    or source['instances'] != target['instances'] or source['width'] != target['width']
                    or blend_stride != 32 or target_size % 32 or target_size >= size
                    or (target_size and not (position and uv and weights))):
                raise ValueError('Invalid LOD relationship')
            streams = {'position': f'{position:08x}', 'uv': f'{uv:08x}', 'blend': f'{weights:08x}',
                       'vertices': target_size // 32} if target_size else None
        levels.append({
            'backend': BACKENDS[backend], **details,
            'strides': [stride, uv_stride, blend_stride], 'source': source, 'target': target,
            'target_streams': streams,
        })
    return {'schema': schema, 'environment': f'{environment:016x}', **layout, 'levels': levels}
