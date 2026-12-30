"""Inspect mod INIs, cached LOD relationships and exported diagnostic pages without loading a mod."""

import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path
import struct
import sys

import ini

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from common.lod_cache import read_mappings


def inspect_buffer(folder, entries):
    filename = entries.get('filename')
    if not filename or entries.get('type', '').lower() != 'buffer':
        return None
    path = Path(filename)
    if path.anchor or '..' in path.parts or ':' in filename:
        return {'error': 'nonlocal_file'}
    path = (folder / path).resolve()
    if not path.is_relative_to(folder) or not path.is_file():
        return {'error': 'unavailable_file'}
    size = path.stat().st_size
    stride = entries.get('stride', '')
    if stride.isdecimal() and len(stride) <= 10 and int(stride):
        rows, remainder = divmod(size, int(stride))
        return {'bytes': size, 'stride': int(stride), 'vertices': rows, 'trailing_bytes': remainder}
    fmt = entries.get('format', '').upper().removeprefix('DXGI_FORMAT_')
    code = {'R16_UINT': '<H', 'R32_UINT': '<I'}.get(fmt)
    if code and size and size <= 32 << 20 and size % struct.calcsize(code) == 0:
        data = path.read_bytes()
        if len(data) != size:
            return {'error': 'file_changed'}
        minimum, maximum = 2**32, 0
        for index, in struct.iter_unpack(code, data):
            minimum = min(minimum, index)
            maximum = max(maximum, index)
        return {'indices': size // struct.calcsize(code), 'min_index': minimum, 'max_index': maximum}
    return {'bytes': size}


def inspect_mod(path):
    text = ini.read_text(path)
    if text is None:
        raise OSError(f'Cannot read {path}')
    sections = defaultdict(lambda: defaultdict(list))
    for line in ini.lines(text, included=True):
        if line.kind == 'value':
            sections[line.section.lower()][line.key.lower()].append(line.value)
    buffers, groups = {}, defaultdict(list)
    calls = defaultdict(list)
    folder = path.resolve().parent
    for name, entries in sections.items():
        fields = {key: values[0] for key, values in entries.items() if len(values) == 1}
        if name.startswith('resource'):
            buffer = inspect_buffer(folder, fields)
            if buffer:
                buffers[name] = buffer
        if name.startswith('textureoverride'):
            if 'lod_group' in fields:
                role = fields.get('lod_role', '').lower()
                slot = None
                if role in ('position', 'texcoord'):
                    if len(entries.get('lod_slot', [])) <= 1:
                        slot = fields.get('lod_slot', '0' if role == 'position' else '1')
                elif role == 'blend':
                    bindings = [key for key in entries if key.startswith('vb') and key[2:].isdecimal()]
                    if len(bindings) == 1 and bindings[0] in fields:
                        slot = bindings[0][2:]
                groups[fields['lod_group'].lower()].append({
                    'section': name, 'role': role or None, 'level': fields.get('lod_level'), 'slot': slot,
                    'hash': fields.get('hash'), 'auto_lod': fields.get('auto_lod'),
                })
            for command in entries.get('run', []):
                calls[command.lower()].append({'section': name, 'hash': fields.get('hash')})
    draws = []
    for name, callers in calls.items():
        body = sections.get(name)
        if not body or 'vb2' not in body or 'draw' not in body:
            continue
        for draw in body['draw']:
            args = [value.strip() for value in draw.split(',')]
            end = sum(map(int, args)) if len(args) == 2 and all(
                value.isdecimal() and len(value) <= 10 for value in args) else None
            inputs = {}
            for slot in ('vb0', 'vb1', 'vb2'):
                if len(body.get(slot, [])) != 1:
                    continue
                resource = body[slot][0].lower()
                vertices = buffers.get(resource, {}).get('vertices')
                inputs[slot] = {'resource': resource, 'missing_vertices':
                                max(0, end - vertices) if end is not None and vertices is not None else None}
            draws.append({'command': name, 'callers': callers, 'draw': draw, 'inputs': inputs})
    return {'ini': str(path), 'groups': groups, 'skin_draws': draws, 'buffers': buffers}


def summarize_events(pages):
    groups = {}
    seen = set()
    fields = ('generation', 'shader', 'index_hash', 'output_hash', 'uv_hash', 'blend_hash')
    for page in pages:
        for event in page['items'] or []:
            identity = page['diagnostics'], event['sequence']
            if event['stage'] != 'lod' or identity in seen:
                continue
            seen.add(identity)
            key = (page['diagnostics'], *(event.get(field) for field in fields))
            if key not in groups:
                groups[key] = {**dict(zip(('diagnostics', *fields), key)), 'reasons': Counter()}
            groups[key]['reasons'][event['reason']] += 1
    return list(groups.values())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('ini', nargs='*', type=Path)
    parser.add_argument('--events', action='append', type=Path, default=[],
                        help='JSON reply from xxmi_list_diagnostic_events, repeat for additional pages')
    parser.add_argument('--mappings', type=Path, help='LOD cache file or Observations/LOD directory')
    args = parser.parse_args()
    if not args.ini and not args.events and not args.mappings:
        parser.error('Specify mod INIs, a mapping cache or diagnostic pages')
    try:
        pages = [json.loads(path.read_bytes()) for path in args.events]
        report = {'static': [inspect_mod(path) for path in args.ini], 'observed': summarize_events(pages)}
        if args.mappings:
            root = args.mappings
            paths = sorted(root.glob('*.bin')) if root.is_dir() else [root]
            report['mappings'] = []
            for path in paths:
                try:
                    record = read_mappings(path)
                except (OSError, ValueError) as error:
                    record = {'error': str(error)}
                report['mappings'].append({'path': str(path), **record})
    except (OSError, ValueError, TypeError, KeyError) as error:
        parser.error(str(error))
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
