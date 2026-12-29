"""Edit buffer views in the disposable iOS copy of a binary glTF."""
from __future__ import annotations

from bisect import bisect_left
import json
from pathlib import Path
import struct


def _objects(value):
    if isinstance(value, dict):
        yield value
        for key, item in value.items():
            if key != 'extras':
                yield from _objects(item)
    elif isinstance(value, list):
        for item in value:
            yield from _objects(item)


def _remove(model, key, removed):
    keep = [i for i in range(len(model[key])) if i not in removed]
    if keep:
        model[key] = [model[key][i] for i in keep]
    else:
        del model[key]
    return {old: new for new, old in enumerate(keep)}


class Glb:
    @staticmethod
    def document(path: Path) -> dict:
        """Read the JSON chunk without loading mesh or image data."""
        with path.open('rb') as stream:
            magic, version, size, length, tag = struct.unpack('<4s4I', stream.read(20))
            if (magic != b'glTF' or version != 2 or tag != 0x4e4f534a or
                    length + 20 > size or size != path.stat().st_size):
                raise ValueError(f'Invalid GLB header in {path}')
            return json.loads(stream.read(length))

    @staticmethod
    def image_candidates(path: Path, sizes: set[int]) -> set[int]:
        # Some exporters leave an unreferenced copy of an image in the BIN
        # chunk. Ignore geometry and only read models with a matching size.
        document = Glb.document(path)
        if not document.get('buffers') or 'uri' in document['buffers'][0]:
            return set()
        candidates = {i for i, view in enumerate(document.get('bufferViews', []))
                      if view.get('buffer') == 0 and view['byteLength'] in sizes}
        if candidates:
            document.pop('images', None)
            candidates.difference_update(obj['bufferView'] for obj in _objects(document) if 'bufferView' in obj)
        return candidates

    def __init__(self, data: bytes):
        magic, version, size, length, tag = struct.unpack_from('<4s4I', data)
        if magic != b'glTF' or version != 2 or size != len(data) or tag != 0x4e4f534a:
            raise ValueError('Invalid GLB header')
        end = 20 + length
        self.model = json.loads(data[20:end])
        size, tag = struct.unpack_from('<2I', data, end)
        if tag != 0x004e4942 or end + 8 + size > len(data):
            raise ValueError('Invalid GLB binary chunk')
        self.binary = data[end + 8:end + 8 + size]
        self.trailing = data[end + 8 + size:]

    def image_index(self, index: int) -> int:
        if not 0 <= index < len(self.model.get('textures', [])):
            raise ValueError(f'Invalid GLB texture index {index}')
        texture = self.model['textures'][index]
        source = texture.get('source', -1)
        if source == -1:
            return -1
        if not 0 <= source < len(self.model.get('images', [])):
            raise ValueError(f'Invalid GLB image index {source}')
        view = self.model['images'][source].get('bufferView')
        if view is None or self.model['bufferViews'][view].get('buffer', 0) != 0:
            return -1
        return source

    def image(self, index: int) -> bytes:
        return self.view_bytes(self.model['images'][index]['bufferView'])

    def view_bytes(self, view_id: int) -> bytes:
        if not 0 <= view_id < len(self.model.get('bufferViews', [])):
            raise ValueError(f'Invalid GLB image view {view_id}')
        view = self.model['bufferViews'][view_id]
        start = view.get('byteOffset', 0)
        stop = start + view['byteLength']
        if view.get('buffer', 0) or not 0 <= start < stop <= len(self.binary):
            raise ValueError('Invalid GLB texture buffer')
        return self.binary[start:stop]

    def detach(self, images: set[int], unused: set[int] | None = None) -> dict[int, int]:
        """Return the new indices of textures still read from this GLB."""
        model = self.model
        # Material slots on mesh primitives still index the original material array.
        # Sailor materials already hold the detached textures by FileId.
        removed = {i for i, item in enumerate(model.get('textures', [])) if item.get('source') in images}
        textures = _remove(model, 'textures', removed) if 'textures' in model else {}
        for obj in _objects(model.get('materials', [])):
            for key in list(obj):
                info = obj[key]
                if key.endswith('Texture') and isinstance(info, dict) and 'index' in info:
                    if info['index'] in removed:
                        del obj[key]
                    else:
                        info['index'] = textures[info['index']]

        dropped = {model['images'][index]['bufferView'] for index in images}
        if unused:
            dropped.update(unused)
        mapping = _remove(model, 'images', images) if 'images' in model else {}
        for texture in _objects(model.get('textures', [])):
            if 'source' in texture:
                texture['source'] = mapping[texture['source']]
        dropped.difference_update(image.get('bufferView') for image in model.get('images', []))

        self.replace_views({i: None for i in dropped})
        return textures

    def replace_views(self, changes: dict[int, bytes | None]) -> None:
        """None removes a view. Keep the alignment of every subsequent range."""
        if not changes:
            return
        model = self.model
        views = model['bufferViews']
        dropped = {i for i, value in changes.items() if value is None}
        spans = {}
        for i, data in changes.items():
            view = views[i]
            if view.get('buffer', 0) != 0:
                raise ValueError('Cannot rewrite an external glTF buffer')
            start = view.get('byteOffset', 0)
            span = (start, view['byteLength'])
            if span in spans and spans[span] != data:
                raise ValueError('Conflicting GLB buffer replacements')
            spans[span] = data
        remap = _remove(model, 'bufferViews', dropped)
        cursor = 0
        compact = bytearray()
        offsets = []
        shifts = [0]
        ends = []
        for (start, length), replacement in sorted(spans.items()):
            if start < cursor or start + length > model['buffers'][0]['byteLength'] or start + length > len(self.binary):
                raise ValueError('Overlapping or truncated GLB buffer views')
            compact.extend(self.binary[cursor:start])
            data = replacement or b''
            compact.extend(data)
            compact.extend(bytes((length - len(data)) % 4))
            cursor = start + length
            offsets.append(start)
            ends.append(cursor)
            shifts.append(cursor - len(compact))
        compact.extend(self.binary[cursor:])

        replaced = {id(views[i]): len(data) for i, data in changes.items() if data is not None}
        for obj in _objects(model):
            if 'bufferView' in obj:
                obj['bufferView'] = remap[obj['bufferView']]
            if obj.get('buffer') == 0 and 'byteLength' in obj:
                begin = obj.get('byteOffset', 0)
                end = begin + obj['byteLength']
                index = bisect_left(offsets, begin)
                if id(obj) in replaced:
                    obj['byteLength'] = replaced[id(obj)]
                elif (index and ends[index-1] > begin) or (index < len(offsets) and offsets[index] < end):
                    raise ValueError('Another GLB range overlaps a rewritten view')
                obj['byteOffset'] = begin - shifts[index]

        model['buffers'][0]['byteLength'] -= len(self.binary) - len(compact)
        self.binary = bytes(compact)

    def encode(self) -> bytes:
        document = json.dumps(self.model, ensure_ascii=False, separators=(',', ':')).encode()
        document += b' ' * (-len(document) % 4)
        chunks = (struct.pack('<I4s', len(document), b'JSON') + document +
                  struct.pack('<I4s', len(self.binary), b'BIN\0') + self.binary + self.trailing)
        return struct.pack('<4s2I', b'glTF', 2, 12 + len(chunks)) + chunks
