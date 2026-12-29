"""Pack standalone COLOR_0 streams in staged iOS GLBs, without changing the source."""
from __future__ import annotations

from array import array
from collections import Counter
import struct
import sys

from Exec.iOS.GlbTextures import Glb, _objects, _remove


def _accessor_uses(model):
    """All glTF 2.0 accessor references, including animation and morph targets."""
    for mesh in model.get('meshes', ()):
        for primitive in mesh['primitives']:
            if 'indices' in primitive:
                yield primitive, 'indices', False
            for name in primitive['attributes']:
                yield primitive['attributes'], name, name == 'COLOR_0'
            for target in primitive.get('targets', ()):
                for name in target:
                    yield target, name, False
    for skin in model.get('skins', ()):
        if 'inverseBindMatrices' in skin:
            yield skin, 'inverseBindMatrices', False
    for animation in model.get('animations', ()):
        for sampler in animation['samplers']:
            yield sampler, 'input', False
            yield sampler, 'output', False


def _independent_views(views):
    # A second view may alias part of a colour range, even with a different ID.
    spans = sorted((v.get('byteOffset', 0), v['byteLength'], i)
                   for i, v in enumerate(views) if v.get('buffer', 0) == 0)
    previous_end = 0
    for n, (start, size, index) in enumerate(spans):
        if start >= previous_end and (n + 1 == len(spans) or start + size <= spans[n+1][0]):
            yield index
        previous_end = max(previous_end, start + size)


def pack(glb: Glb) -> tuple[int, int]:
    model = glb.model
    # Unknown extensions may refer to accessors or compressed byte ranges.
    if glb.trailing or any(not name.startswith('KHR_materials_') and name not in (
            'KHR_texture_transform', 'KHR_texture_basisu', 'EXT_texture_webp',
            'KHR_lights_punctual', 'KHR_mesh_quantization') for name in model.get('extensionsUsed', ())):
        return 0, 0
    uses = list(_accessor_uses(model))
    candidates = {obj[key] for obj, key, color in uses if color}
    candidates.difference_update(obj[key] for obj, key, color in uses if not color)
    if not candidates:
        return 0, 0
    accessors = model['accessors']
    views = model.get('bufferViews', [])
    standalone = set(_independent_views(views))
    references = Counter(obj['bufferView'] for obj in _objects(model) if 'bufferView' in obj)
    changes = {}
    white = set()
    for index in sorted(candidates):
        acc = accessors[index]
        view_id = acc.get('bufferView')
        if (view_id not in standalone or references[view_id] != 1 or acc.get('byteOffset', 0) or
                'sparse' in acc or acc['componentType'] != 5126 or acc['type'] not in ('VEC3', 'VEC4')):
            continue
        channels = 3 if acc['type'] == 'VEC3' else 4
        view = views[view_id]
        if (view.get('byteStride', channels * 4) != channels * 4 or acc['count'] <= 0 or
                view['byteLength'] != acc['count'] * channels * 4):
            continue
        values = array('f', glb.view_bytes(view_id))
        if sys.byteorder != 'little':
            values.byteswap()
        # Preserve HDR colours, negative masks and non-finite payloads exactly.
        if not all(0. <= v <= 1. for v in values):
            continue
        if all(v == 1. for v in values):
            # A missing COLOR_0 defaults to opaque white in the Sailor importer.
            white.add(index)
            changes[view_id] = None
            continue
        packed = bytes(int(v * 255. + .5) for v in values)
        if channels == 3:
            # Vertex attributes must start at a multiple of four bytes.
            rgba = bytearray(b'\xff') * (4 * acc['count'])
            for channel in range(3):
                rgba[channel::4] = packed[channel::3]
            packed = bytes(rgba)
        changes[view_id] = packed
        acc.update(type='VEC4', componentType=5121, normalized=True)
        acc.pop('min', None)
        acc.pop('max', None)
        if 'byteStride' in view:
            view['byteStride'] = 4
    if white:
        mapping = _remove(model, 'accessors', white)
        for obj, key, color in uses:
            if color and obj[key] in white:
                del obj[key]
            else:
                obj[key] = mapping[obj[key]]
    glb.replace_views(changes)
    return len(changes) - len(white), len(white)


def cook(paths) -> None:
    streams = removed = savings = 0
    for path in paths:
        if path.suffix.lower() != '.glb':
            continue
        with path.open('rb') as src:
            head = src.read(20)
            _, _, size, length, _ = struct.unpack('<4s4I', head)
            if length + 28 > size or b'COLOR_0' not in src.read(length):
                continue
        glb = Glb(path.read_bytes())
        colors, white = pack(glb)
        if colors or white:
            output = glb.encode()
            path.write_bytes(output)
            savings += size - len(output)
            streams += colors
            removed += white
    print(f'iPhone vertex colours: {streams} RGBA8, {removed} white streams omitted, {savings:,} bytes before ZIP')
