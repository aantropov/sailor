"""Convert eligible textures in a disposable Sailor workspace before packing."""
from __future__ import annotations

from collections import defaultdict
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import uuid
from urllib.parse import unquote

from build_ios import CONTENT_ARCHIVES, TEXTURE_ARCHIVE, within, yaml_mapping
from Exec.iOS.GlbTextures import Glb


OPTIONS = ('--compression_format=ASTC4x4', '--compression_quality=Production',
           '--alpha_mode=Preserve', '--max_mipmaps=16')
SRGB_OPTIONS = ('--srgb_format', '--gamma_in=sRGB', '--gamma_out=sRGB')
FORMATS = {'R8G8B8A8_SRGB': 'ASTC_4x4_SRGB_BLOCK', 'R8G8B8A8_UNORM': 'ASTC_4x4_UNORM_BLOCK'}


def configuration() -> str:
    converter = Path(subprocess.check_output(['xcrun', '-f', 'textureconverter'], text=True).strip())
    options = (converter, converter.stat().st_mtime_ns, OPTIONS, SRGB_OPTIONS)
    return hashlib.sha256(repr(options).encode()).hexdigest()


def eligible(meta: dict) -> bool:
    return (meta.get('assetInfoType') == 'Sailor::TextureAssetInfo' and meta.get('bShouldGenerateMips') and
            not meta.get('bShouldKeepCpuBuffers') and not meta.get('bShouldSupportStorageBinding') and
            meta.get('reduction') == 'Average' and meta.get('format') in FORMATS)


def image_type(data: bytes) -> str:
    if data.startswith(b'\x89PNG\r\n\x1a\n'):
        return '.png'
    if data.startswith(b'\xff\xd8'):
        return '.jpg'
    return ''


def check_layout(path: Path, srgb: bool) -> int:
    # The player transfers one contiguous mip tail directly to the staging buffer.
    with path.open('rb') as source:
        identifier, fmt, unit, w, h, depth, layers, faces, count, compression = struct.unpack(
            '<12s9I', source.read(48))
        if (identifier != b'\xabKTX 20\xbb\r\n\x1a\n' or fmt != (158 if srgb else 157) or unit != 1 or
                min(w, h) < 1 or max(w, h) > 16384 or depth or layers or faces != 1 or
                count != max(w, h).bit_length() or compression):
            raise ValueError(f'Unsupported ASTC texture header in {path}')
        source.seek(80)
        end = total = path.stat().st_size
        for level in range(count):
            offset, length, raw = struct.unpack('<3Q', source.read(24))
            size = ((w + 3) // 4) * ((h + 3) // 4) * 16
            if length != size or raw != size or offset + length != end or offset < 80 + 24 * count or offset % 16:
                raise ValueError(f'Invalid ASTC level {level} in {path}')
            end = offset
            w, h = max(1, w // 2), max(1, h // 2)
    return total


def strip_top_level(source: Path, destination: Path) -> None:
    """Re-index the existing ASTC blocks without resampling or recompressing."""
    with source.open('rb') as stream:
        header = bytearray(stream.read(80))
        count, _, dfd, dfd_size, keys, key_size, global_offset, global_size = struct.unpack_from('<6I2Q', header, 40)
        if count == 1:
            os.link(source, destination)
            return
        if (dfd != 80 + count * 24 or (key_size and keys != dfd + dfd_size) or global_offset or global_size):
            raise ValueError(f'Unexpected KTX2 metadata in {source}')
        levels = list(struct.iter_unpack('<3Q', stream.read(count * 24)))
        data_start = levels[-1][0]
        metadata_size = dfd_size + key_size
        if dfd + metadata_size > data_start:
            raise ValueError(f'Overlapping KTX2 metadata in {source}')
        metadata = stream.read(metadata_size)
        width, height = struct.unpack_from('<2I', header, 20)
        struct.pack_into('<2I', header, 20, max(1, width >> 1), max(1, height >> 1))
        struct.pack_into('<I', header, 40, count - 1)
        struct.pack_into('<I', header, 48, dfd - 24)
        if key_size:
            struct.pack_into('<I', header, 56, keys - 24)
        # Each ASTC block is 16 bytes. Dropping a 24-byte index entry
        # changes the padding between the metadata and the first block.
        prefix = dfd - 24 + metadata_size
        padding = -prefix % 16
        shift = data_start - (prefix + padding)
        with destination.open('xb') as output:
            output.write(header)
            for offset, size, raw in levels[1:]:
                output.write(struct.pack('<3Q', offset - shift, size, raw))
            output.write(metadata)
            output.write(bytes(padding))
            stream.seek(data_start)
            output.write(stream.read(levels[0][0] - data_start))


class Converter:
    def __init__(self, cache: Path, scratch: Path, output: Path, config: str, strip_top_mip: bool):
        self.cache = cache / 'TextureMips'
        self.cache.mkdir(exist_ok=True)
        self.scratch = scratch
        self.output = output
        self.output.mkdir(parents=True)
        self.converter = subprocess.check_output(['xcrun', '-f', 'textureconverter'], text=True).strip()
        self.config = config
        self.strip_top_mip = strip_top_mip
        self.marker = cache / 'TextureMips.json'
        prior = json.loads(self.marker.read_bytes()) if self.marker.is_file() else {}
        self.previous = prior.get('textures', {}) if prior.get('config') == config else {}
        self.current = {}
        self.payloads = {}
        self.image_sizes = set()
        self.assets = {}
        self.converted = 0
        self.marker.unlink(missing_ok=True)

    def payload(self, key: str, data: bytes, source_hash: str, srgb: bool) -> str:
        digest = source_hash + ('-srgb' if srgb else '-linear')
        if digest in self.payloads:
            return self.payloads[digest]
        dest = self.cache / key
        previous = self.previous.get(key, {})
        if (previous.get('digest') != digest or not dest.is_file() or
                dest.stat().st_size != previous['size']):
            source, target = self.scratch / ('input' + image_type(data)), self.scratch / key
            source.write_bytes(data)
            flags = OPTIONS + (SRGB_OPTIONS if srgb else ())
            result = subprocess.run([self.converter, *flags, '--output=' + str(target), source],
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            if result.returncode:
                raise ValueError(f'iPhone texture conversion failed for {key}: {result.stdout}')
            size = check_layout(target, srgb)
            target.replace(dest)
            self.converted += 1
            if self.converted % 100 == 0:
                print(f'Cooked {self.converted} iPhone textures', flush=True)
        else:
            size = check_layout(dest, srgb)
        self.current[key] = dict(digest=digest, size=size)
        self.payloads[digest] = key
        # Always cache the full chain. Test builds drop mip zero in their
        # private packaging directory, leaving subsequent builds unaffected.
        if self.strip_top_mip:
            strip_top_level(dest, self.output / key)
            check_layout(self.output / key, srgb)
        else:
            os.link(dest, self.output / key)
        return key

    def move(self, root: Path, uid: str, entry: dict, data: bytes, alias: bool) -> None:
        if uid in self.assets:
            raise ValueError(f'Duplicate texture FileId {uid}')
        key = str(uuid.UUID(uid)).upper() + '.ktx2'
        meta = entry['metadata']
        source_hash = hashlib.sha256(data).hexdigest()
        self.image_sizes.add(len(data))
        payload = self.payload(key, data, source_hash, meta['format'] == 'R8G8B8A8_SRGB')
        cooked = dict(meta, filename=payload, glbTextureIndex=-1, format=FORMATS[meta['format']])
        record = dict(path=payload, metadata=cooked, sourceHash=source_hash)
        if alias:
            record['alias'] = entry['path']
        if key != payload:
            record['meta'] = key + '.asset'
        self.assets[uid] = record
        (self.output / (key + '.asset')).write_text(json.dumps(cooked), encoding='utf-8')
        if 'meta' in entry or meta.get('glbTextureIndex', -1) < 0:
            within(root, entry.get('meta', entry['path'] + '.asset')).unlink(missing_ok=True)

    def finish(self):
        catalog = dict(version=1, assets=self.assets)
        (self.output / 'assets.yaml').write_text(json.dumps(catalog, ensure_ascii=False), encoding='utf-8')
        for path in self.cache.glob('*.ktx2'):
            if path.name not in self.current:
                path.unlink()
        stamp = self.scratch / self.marker.name
        stamp.write_text(json.dumps(dict(version=1, config=self.config, textures=self.current)), encoding='utf-8')
        stamp.replace(self.marker)
        print(f'iPhone ASTC textures: {len(self.assets)} assets, {len(self.current)} payloads, '
              f'{self.converted} converted', flush=True)


def convert_glb(converter: Converter, root: Path, path: Path, assets: dict, ids: list[str]) -> None:
    model = Glb(path.read_bytes())
    by_image = defaultdict(list)
    for uid in ids:
        meta = assets[uid]['metadata']
        index = meta.get('glbTextureIndex', -1)
        if meta['assetInfoType'] == 'Sailor::TextureAssetInfo' and index >= 0:
            image = model.image_index(index)
            if image >= 0:
                by_image[image].append(uid)

    removed = set()
    for image, group in by_image.items():
        # A CPU and GPU asset can share one image. It must stay in the model
        # when any of its consumers requires the original encoded bytes.
        if not all(eligible(assets[uid]['metadata']) for uid in group):
            continue
        data = model.image(image)
        if not image_type(data):
            continue
        for uid in group:
            converter.move(root, uid, assets.pop(uid), data, False)
        removed.add(image)
    if not removed:
        return
    indices = model.detach(removed)
    for uid in ids:
        if uid in assets:
            entry = assets[uid]
            meta = entry['metadata']
            index = meta.get('glbTextureIndex', -1)
            if index >= 0 and indices[index] != index:
                meta['glbTextureIndex'] = indices[index]
                within(root, entry['meta']).write_text(json.dumps(meta, ensure_ascii=False), encoding='utf-8')
    path.write_bytes(model.encode())


def remove_duplicate_images(models: list[Path], converter: Converter) -> None:
    # Some models have explicit Sailor materials and no embedded texture
    # assets, but carry another copy of the same image in their GLB payload.
    converted = {record['sourceHash'] for record in converter.assets.values()}
    if not converted:
        return
    for path in models:
        candidates = Glb.image_candidates(path, converter.image_sizes)
        if not candidates:
            continue
        model = Glb(path.read_bytes())
        matches = {i for i in candidates if hashlib.sha256(model.view_bytes(i)).hexdigest() in converted}
        if matches:
            removed = {i for i, image in enumerate(model.model.get('images', [])) if image.get('bufferView') in matches}
            model.detach(removed, matches)
            path.write_bytes(model.encode())


def cook(staged: Path, cache: Path, config: str, strip_top_mip: bool = False) -> None:
    with tempfile.TemporaryDirectory(dir=cache) as temp:
        converter = Converter(cache, Path(temp), staged / TEXTURE_ARCHIVE[0], config, strip_top_mip)
        # Visit the game first so shadowed engine assets remain ID-only.
        winners = set()
        models = []
        for folder, _ in reversed(CONTENT_ARCHIVES):
            root = staged / folder
            catalog = root / 'assets.yaml'
            document = yaml_mapping(catalog)
            assets = document['assets']
            groups = defaultdict(list)
            for uid, entry in sorted(assets.items()):
                groups[entry['path']].append(uid)
            # Both JSON and binary glTF may refer to external images. Their
            # loader opens URI paths directly, bypassing catalog aliases.
            external = set()
            embedded = set()
            for name in groups:
                if not name.lower().endswith(('.gltf', '.glb')):
                    continue
                document_path = within(root, name)
                model = (Glb.document(document_path) if name.lower().endswith('.glb') else
                         json.loads(document_path.read_bytes()))
                for image in model.get('images', []):
                    uri = image.get('uri', '')
                    if uri and not uri.startswith('data:'):
                        external.add((document_path.parent / unquote(uri)).resolve())
                    if 'bufferView' in image and 'uri' not in model['buffers'][0]:
                        embedded.add(name)
            for name, ids in groups.items():
                metadata = [assets[uid]['metadata'] for uid in ids]
                if not any(eligible(meta) for meta in metadata):
                    if name.lower().endswith('.glb') and all(
                            meta['assetInfoType'] == 'Sailor::ModelAssetInfo' and
                            meta.get('bShouldGenerateMaterials') is False and meta.get('materials') and
                            all(ref in assets for ref in meta['materials']) for meta in metadata):
                        models.append(within(root, name))
                    continue
                path = within(root, name)
                suffix = path.suffix.lower()
                if suffix == '.glb' and name in embedded:
                    convert_glb(converter, root, path, assets, ids)
                elif suffix in ('.png', '.jpg', '.jpeg') and path not in external and all(map(eligible, metadata)):
                    data = path.read_bytes()
                    if not image_type(data):
                        continue
                    for uid in ids:
                        entry = assets.pop(uid)
                        alias = 'meta' not in entry and name.casefold() not in winners
                        converter.move(root, uid, entry, data, alias)
                    path.unlink()
            winners.update(name.casefold() for name in groups)
            catalog.write_text(json.dumps(document, ensure_ascii=False), encoding='utf-8')
        remove_duplicate_images(models, converter)
        converter.finish()
