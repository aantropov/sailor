#!/usr/bin/env python3
"""Bake static mesh-only world roots into streamed cells and material-preserving HLODs.

Requires numpy and PyYAML. Build the adjacent SailorChunkSimplifier shared library
with the engine's vcpkg toolchain, then pass --simplifier <library>. Originals and
their metadata are read-only. Output must be a new directory under project Content.
Unsupported assets, global background geometry and gameplay remain resident.
"""
from __future__ import annotations

import argparse
import collections
import copy
import ctypes
import hashlib
import json
import math
import os
from pathlib import Path
import struct
import tempfile
import uuid

import numpy as np
import yaml

VERSION = 1
NAMESPACE = uuid.UUID("7cfba947-e89d-4ca5-a117-f262eec28a45")
DTYPES = {5120: np.int8, 5121: np.uint8, 5122: np.dtype("<i2"),
          5123: np.dtype("<u2"), 5125: np.dtype("<u4"), 5126: np.dtype("<f4")}
WIDTHS = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4, "MAT4": 16}


def asset_id(key):
    return "{" + str(uuid.uuid5(NAMESPACE, key)).upper() + "}"


def object_id(key):
    return uuid.uuid5(NAMESPACE, key).hex.upper()[:20]


def valid_material_id(value):
    if not isinstance(value, str) or not value or value == "NullFileId":
        return False
    try:
        uuid.UUID(value.strip("{}"))
        return True
    except ValueError:
        return False


def write_yaml(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(yaml.safe_dump(value, sort_keys=False, allow_unicode=True), encoding="utf-8")


def write_world(path, value, key):
    write_yaml(path, value)
    identity = asset_id(key)
    write_yaml(Path(str(path) + ".asset"), {"assetInfoType": "Sailor::WorldPrefabAssetInfo",
                                           "fileId": identity, "filename": path.name})
    return identity


def trs(position=(0, 0, 0), rotation=(0, 0, 0, 1), scale=(1, 1, 1)):
    x, y, z, w = np.asarray(rotation, dtype=np.float64)[:4]
    norm = x*x + y*y + z*z + w*w
    if norm < 1e-15:
        raise ValueError("invalid zero quaternion")
    k = 2.0 / norm
    r = np.array([[1-k*(y*y+z*z), k*(x*y-z*w), k*(x*z+y*w)],
                  [k*(x*y+z*w), 1-k*(x*x+z*z), k*(y*z-x*w)],
                  [k*(x*z-y*w), k*(y*z+x*w), 1-k*(x*x+y*y)]])
    result = np.eye(4)
    result[:3, :3] = r @ np.diag(np.asarray(scale)[:3])
    result[:3, 3] = np.asarray(position)[:3]
    return result


class Gltf:
    def __init__(self, path):
        self.path = path
        raw = path.read_bytes()
        self.buffers = []
        if path.suffix.lower() == ".glb":
            magic, version, length = struct.unpack_from("<III", raw)
            if magic != 0x46546c67 or version != 2 or length != len(raw):
                raise ValueError("invalid GLB container")
            cursor = 12
            while cursor < length:
                count, kind = struct.unpack_from("<II", raw, cursor)
                chunk = raw[cursor+8:cursor+8+count]
                if len(chunk) != count:
                    raise ValueError("truncated GLB")
                if kind == 0x4e4f534a:
                    self.doc = json.loads(chunk)
                elif kind == 0x004e4942:
                    self.buffers.append(chunk)
                cursor += count + 8
        else:
            self.doc = json.loads(raw)
        for i, buffer in enumerate(self.doc.get("buffers", [])):
            if i < len(self.buffers):
                continue
            uri = buffer.get("uri", "")
            source = (path.parent / uri).resolve()
            if not uri or ":" in uri or not source.is_relative_to(path.parent.resolve()):
                raise ValueError("external buffer must be a local contained file")
            self.buffers.append(source.read_bytes())

    def accessor(self, index):
        a = self.doc["accessors"][index]
        if "sparse" in a or "bufferView" not in a:
            raise ValueError("sparse or implicit accessor remains resident")
        v = self.doc["bufferViews"][a["bufferView"]]
        if v.get("extensions"):
            raise ValueError("compressed buffer remains resident")
        dtype = np.dtype(DTYPES[a["componentType"]])
        width = WIDTHS[a["type"]]
        stride = v.get("byteStride", dtype.itemsize * width)
        offset = v.get("byteOffset", 0) + a.get("byteOffset", 0)
        count = a["count"]
        if count < 0 or stride < dtype.itemsize * width or offset < 0:
            raise ValueError("invalid accessor layout")
        end = offset + (count - 1) * stride + dtype.itemsize * width if count else offset
        source = self.buffers[v.get("buffer", 0)]
        if end > len(source) or end > v.get("byteOffset", 0) + v["byteLength"]:
            raise ValueError("accessor exceeds buffer")
        result = np.ndarray((count, width), dtype=dtype, buffer=source,
                            offset=offset, strides=(stride, dtype.itemsize)).copy()
        if a.get("normalized", False) and dtype.kind in "iu":
            info = np.iinfo(dtype)
            result = np.maximum(result.astype(np.float32) / info.max, -1.0)
        return result

    def geometry(self, world_matrix, metadata, mesh_index=-1):
        if self.doc.get("skins") or self.doc.get("animations"):
            raise ValueError("animated model remains resident")
        materials = metadata.get("materials") or []
        if not materials:
            raise ValueError("model has no explicit material asset mapping")
        scene = self.doc.get("scenes", [{}])[self.doc.get("scene", 0)]
        nodes = self.doc.get("nodes", [])
        roots = scene.get("nodes", [i for i in range(len(nodes))
                    if not any(i in node.get("children", []) for node in nodes)])
        result = []

        def visit(index, parent, seen):
            if index in seen:
                raise ValueError("cyclic glTF node hierarchy")
            node = nodes[index]
            local = np.asarray(node["matrix"], dtype=np.float64).reshape((4, 4), order="F") \
                if "matrix" in node else trs(node.get("translation", (0, 0, 0)),
                                             node.get("rotation", (0, 0, 0, 1)), node.get("scale", (1, 1, 1)))
            matrix = parent @ local
            if "mesh" in node and (mesh_index < 0 or mesh_index == node["mesh"]):
                normal_matrix = np.linalg.inv(matrix[:3, :3]).T
                for primitive in self.doc["meshes"][node["mesh"]]["primitives"]:
                    if primitive.get("mode", 4) != 4 or primitive.get("targets") or primitive.get("extensions"):
                        raise ValueError("unsupported primitive remains resident")
                    attrs = primitive["attributes"]
                    if "JOINTS_0" in attrs or "WEIGHTS_0" in attrs:
                        raise ValueError("skinned primitive remains resident")
                    positions = self.accessor(attrs["POSITION"]).astype(np.float64)
                    positions = positions @ matrix[:3, :3].T + matrix[:3, 3]
                    indices = self.accessor(primitive["indices"]).reshape(-1).astype(np.uint32) \
                        if "indices" in primitive else np.arange(len(positions), dtype=np.uint32)
                    if len(indices) % 3 or not len(indices) or indices.max() >= len(positions):
                        raise ValueError("invalid triangle indices")
                    if np.linalg.det(matrix[:3, :3]) < 0:
                        indices = indices.reshape(-1, 3)[:, [0, 2, 1]].reshape(-1)
                    if "NORMAL" in attrs:
                        normals = self.accessor(attrs["NORMAL"]) @ normal_matrix.T
                    else:
                        normals = np.zeros_like(positions)
                        faces = indices.reshape(-1, 3)
                        face_normals = np.cross(positions[faces[:, 1]] - positions[faces[:, 0]],
                                                positions[faces[:, 2]] - positions[faces[:, 0]])
                        for corner in range(3):
                            np.add.at(normals, faces[:, corner], face_normals)
                    normals /= np.maximum(np.linalg.norm(normals, axis=1, keepdims=True), 1e-20)
                    uv = self.accessor(attrs["TEXCOORD_0"]) if "TEXCOORD_0" in attrs else np.zeros((len(positions), 2))
                    if metadata.get("bFlipTexcoordY", False):
                        uv[:, 1] = 1 - uv[:, 1]
                    colors = self.accessor(attrs["COLOR_0"]) if "COLOR_0" in attrs else np.ones((len(positions), 4))
                    if colors.shape[1] == 3:
                        colors = np.column_stack((colors, np.ones(len(colors))))
                    material_slot = primitive.get("material", 0)
                    if material_slot < 0 or material_slot >= len(materials):
                        raise ValueError("primitive material has no asset mapping")
                    if not valid_material_id(materials[material_slot]):
                        raise ValueError("selected primitive material mapping is invalid")
                    vertices = np.ascontiguousarray(np.column_stack((positions, normals, uv, colors)), dtype=np.float32)
                    if vertices.shape[1] != 12 or not np.isfinite(vertices).all():
                        raise ValueError("invalid vertex attributes")
                    result.append((materials[material_slot], vertices, indices))
            for child in node.get("children", []):
                visit(child, matrix, seen | {index})

        scale = float(metadata.get("unitScale", 1))
        scaled = world_matrix @ np.diag((scale, scale, scale, 1))
        for root in roots:
            visit(root, scaled, set())
        if not result:
            raise ValueError("model contains no supported geometry")
        return result


def file_digest(path):
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for block in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(block)
    return digest.digest()


def write_glb(path, geometries, reuse_path=None):
    doc = {"asset": {"version": "2.0", "generator": "Sailor world chunks v1"},
           "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
           "meshes": [{"primitives": []}], "materials": [], "accessors": [], "bufferViews": []}
    binary = bytearray()

    def accessor(array, kind, target):
        array = np.ascontiguousarray(array, dtype="<u4" if kind == "SCALAR" else "<f4")
        while len(binary) % 4:
            binary.append(0)
        offset = len(binary)
        binary.extend(array.tobytes())
        view = len(doc["bufferViews"])
        doc["bufferViews"].append({"buffer": 0, "byteOffset": offset, "byteLength": array.nbytes, "target": target})
        record = {"bufferView": view, "componentType": 5125 if kind == "SCALAR" else 5126,
                  "count": len(array), "type": kind}
        if kind == "VEC3":
            record.update(min=array.min(axis=0).tolist(), max=array.max(axis=0).tolist())
        doc["accessors"].append(record)
        return len(doc["accessors"]) - 1

    for material, vertices, indices in geometries:
        slot = len(doc["materials"])
        doc["materials"].append({"name": material})
        attrs = {"POSITION": accessor(vertices[:, :3], "VEC3", 34962),
                 "NORMAL": accessor(vertices[:, 3:6], "VEC3", 34962),
                 "TEXCOORD_0": accessor(vertices[:, 6:8], "VEC2", 34962),
                 "COLOR_0": accessor(vertices[:, 8:12], "VEC4", 34962)}
        doc["meshes"][0]["primitives"].append({"attributes": attrs,
            "indices": accessor(indices, "SCALAR", 34963), "material": slot, "mode": 4})
    doc["buffers"] = [{"byteLength": len(binary)}]
    encoded = json.dumps(doc, separators=(",", ":")).encode()
    encoded += b" " * (-len(encoded) % 4)
    binary.extend(b"\0" * (-len(binary) % 4))
    length = 12 + 8 + len(encoded) + 8 + len(binary)
    path.write_bytes(struct.pack("<III", 0x46546c67, 2, length) + struct.pack("<II", len(encoded), 0x4e4f534a)
                     + encoded + struct.pack("<II", len(binary), 0x004e4942) + binary)
    if reuse_path and reuse_path.is_file() and not reuse_path.is_symlink() \
            and reuse_path.stat().st_size == path.stat().st_size and file_digest(reuse_path) == file_digest(path):
        link = path.with_name(path.name+".link")
        try:
            os.link(reuse_path, link)
            os.replace(link, path)
            return True
        except OSError:
            if link.exists():
                link.unlink()
            # Cross-device filesystems cannot hardlink; keep the verified new file.
    return False


class Simplifier:
    def __init__(self, path):
        self.library = ctypes.CDLL(str(path.resolve()))
        self.function = self.library.SailorSimplifyChunk
        self.function.restype = ctypes.c_size_t
        self.function.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p,
                                  ctypes.c_size_t, ctypes.c_size_t, ctypes.c_size_t, ctypes.c_float]

    def reduce(self, vertices, indices, ratio, error):
        # Weld identical complete vertices while retaining UV/normal/color seams.
        vertices, inverse = np.unique(vertices, axis=0, return_inverse=True)
        vertices = np.ascontiguousarray(vertices, dtype=np.float32)
        indices = np.ascontiguousarray(inverse[indices], dtype=np.uint32)
        result = np.empty_like(indices)
        count = self.function(result.ctypes.data, indices.ctypes.data, len(indices), vertices.ctypes.data,
                              len(vertices), vertices.strides[0], max(3, int(len(indices)*ratio)//3*3), error)
        if count < 3 or count > len(indices) or count % 3:
            raise ValueError("simplifier returned invalid geometry")
        result = result[:count]
        used, remap = np.unique(result, return_inverse=True)
        return np.ascontiguousarray(vertices[used]), np.ascontiguousarray(remap, dtype=np.uint32)


def mesh_prefab(name, model, key, position=(0, 0, 0)):
    identity = object_id(key)
    component = uuid.uuid5(NAMESPACE, key+"/component").hex.upper() + "_" + identity
    return {"gameObjects": [{"name": name, "mobilityType": "Static", "position": list(position)+[1],
                            "rotation": [0, 0, 0, 1], "scale": [1, 1, 1, 1], "parentIndex": 4294967295,
                            "instanceId": identity, "components": [0]}],
            "components": [{"typename": "Sailor::MeshRendererComponent", "overrideProperties": {
                "model": {"fileId": model, "instanceId": "NullInstanceId"},
                "fileId": "NullFileId", "instanceId": component}}]}


def retained_instance_prefab(source, key):
    """Keep source rendering semantics; only replace scene-local object identities."""
    result = copy.deepcopy(source)
    identity = object_id(key)
    result["gameObjects"][0]["instanceId"] = identity
    result["components"][0]["overrideProperties"]["instanceId"] = \
        uuid.uuid5(NAMESPACE, key+"/component").hex.upper()+"_"+identity
    return result


def prepare(args):
    content = args.content.resolve()
    output = args.output.resolve()
    if not output.is_relative_to(content) or output == content or output.exists():
        raise ValueError("output must be a new subdirectory of project Content")
    if not (0 < args.ratio < 1) or not (0 < args.error < 1) or not math.isfinite(args.cell_size) or args.cell_size <= 0:
        raise ValueError("invalid HLOD reduction parameters")
    if not (0 < args.far_ratio <= args.ratio) or not (args.error <= args.far_error < 1):
        raise ValueError("far HLOD must use a lower ratio and no tighter error bound")
    if not all(math.isfinite(x) for x in (args.full_distance, args.proxy_switch_distance, args.proxy_distance, args.hysteresis)) \
            or args.hysteresis < 0 or args.full_distance <= args.hysteresis \
            or args.proxy_switch_distance <= args.full_distance + args.hysteresis \
            or args.proxy_distance <= args.proxy_switch_distance + args.hysteresis:
        raise ValueError("invalid chunk loading distances")
    preserve_count = getattr(args, "preserve_instancing_min_count", 0)
    preserve_queues = set(getattr(args, "preserve_render_queue", []))
    if preserve_count < 0 or preserve_count == 1 or not preserve_queues <= {"Opaque", "Masked", "Transparent"}:
        raise ValueError("instance preservation needs a zero/at-least-two count and known render queues")
    simplifier = Simplifier(args.simplifier)
    world_text = args.world.read_bytes()
    world = yaml.safe_load(world_text)
    metadata = {}
    material_queues = {}
    for root in [args.engine_content, content]:
        if not root:
            continue
        for path in root.rglob("*.asset"):
            if path.name.endswith((".glb.asset", ".gltf.asset")):
                record = yaml.safe_load(path.read_text(encoding="utf-8"))
                metadata[record.get("fileId")] = (Path(str(path)[:-6]), record)
            elif preserve_queues and path.name.endswith(".mat.asset"):
                record = yaml.safe_load(path.read_text(encoding="utf-8"))
                material_path = Path(str(path)[:-6])
                if material_path.is_file():
                    material = yaml.safe_load(material_path.read_text(encoding="utf-8"))
                    material_queues[record.get("fileId")] = material.get("renderQueue", "Opaque")
    resident = []
    chunks = {}
    reasons = collections.Counter()
    stats = {"version": VERSION, "source": str(args.world), "sourceSha256": hashlib.sha256(world_text).hexdigest(),
             "cellSize": args.cell_size, "targetRatio": args.ratio, "relativeError": args.error,
             "sourcePrefabs": len(world["prefabs"]), "streamedPrefabs": 0, "sourceTriangles": 0,
             "proxyTriangles": 0, "farProxyTriangles": 0, "farTargetRatio": args.far_ratio,
             "farRelativeError": args.far_error, "reusedGeometryFiles": 0, "reusedGeometryBytes": 0, "chunks": [],
             "preserveInstancingMinCount": preserve_count, "preserveRenderQueues": sorted(preserve_queues),
             "preservedInstancePrefabs": 0, "preservedInstanceTriangles": 0, "pureInstanceChunks": 0}
    for prefab in world["prefabs"]:
        try:
            objects, components = prefab.get("gameObjects", []), prefab.get("components", [])
            if prefab.get("fileId") or len(objects) != 1 or len(components) != 1:
                raise ValueError("linked or multi-object prefab remains resident")
            obj, component = objects[0], components[0]
            if any(obj.get("name", "").startswith(prefix) for prefix in args.resident_name_prefix):
                raise ValueError("project-owned gameplay geometry remains resident")
            if obj.get("mobilityType") != "Static" or obj.get("parentIndex", 4294967295) != 4294967295 \
                    or component.get("typename") != "Sailor::MeshRendererComponent":
                raise ValueError("gameplay or nonstatic prefab remains resident")
            props = component["overrideProperties"]
            model = props.get("model", {}).get("fileId")
            if model not in metadata:
                raise ValueError("missing model metadata")
            path, meta = metadata[model]
            if not valid_material_id(model):
                raise ValueError("invalid source model asset identity remains resident")
            default_materials = list(meta.get("materials") or [])
            if any(value not in (None, "", "NullFileId") and not valid_material_id(value) for value in default_materials):
                raise ValueError("invalid default material metadata remains resident")
            if props.get("overrideMaterials"):
                effective_materials = list(default_materials)
                for i, value in enumerate(props["overrideMaterials"]):
                    if value and value != "NullFileId":
                        if not valid_material_id(value):
                            raise ValueError("invalid override material identity remains resident")
                        while len(effective_materials) <= i:
                            effective_materials.append(effective_materials[-1] if effective_materials else value)
                        effective_materials[i] = value
                meta = dict(meta, materials=effective_materials)
            matrix = trs(obj.get("position", (0, 0, 0)), obj.get("rotation", (0, 0, 0, 1)),
                         obj.get("scale", (1, 1, 1)))
            geometries = Gltf(path).geometry(matrix, meta, props.get("meshIndex", -1))
            minimum = np.min([v[:, :3].min(axis=0) for _, v, _ in geometries], axis=0)
            maximum = np.max([v[:, :3].max(axis=0) for _, v, _ in geometries], axis=0)
            if np.any((maximum-minimum)[[0, 2]] > args.cell_size * 2):
                raise ValueError("global background or oversized geometry remains resident")
            center = (minimum+maximum)/2
            cell = (math.floor(center[0]/args.cell_size), math.floor(center[2]/args.cell_size))
            chunk = chunks.setdefault(cell, {"prefabs": [], "geometry": collections.defaultdict(list),
                                             "min": minimum, "max": maximum, "models": set(), "materials": set(),
                                             "generateBLAS": False, "keepCpuBuffers": False, "entries": []})
            chunk["prefabs"].append(prefab)
            chunk["min"] = np.minimum(chunk["min"], minimum)
            chunk["max"] = np.maximum(chunk["max"], maximum)
            chunk["models"].add(model)
            chunk["materials"].update(value for value in default_materials if valid_material_id(value))
            chunk["generateBLAS"] |= bool(meta.get("bGenerateBLAS", True))
            chunk["keepCpuBuffers"] |= bool(meta.get("bShouldKeepCpuBuffers", False))
            entry_materials = {value for value in default_materials + list(props.get("overrideMaterials") or [])
                               if valid_material_id(value)}
            for material, vertices, indices in geometries:
                chunk["materials"].add(material)
                entry_materials.add(material)
            chunk["entries"].append({"prefab": prefab, "model": model, "geometry": geometries,
                                     "materials": entry_materials})
            stats["streamedPrefabs"] += 1
        except (ValueError, KeyError, IndexError, OSError, np.linalg.LinAlgError) as error:
            resident.append(prefab)
            reasons[str(error)] += 1
    if not chunks:
        raise ValueError("no eligible static meshes; no output written")
    model_counts = collections.Counter(entry["model"] for chunk in chunks.values() for entry in chunk["entries"])
    for chunk in chunks.values():
        chunk["preserved"] = []
        for entry in chunk.pop("entries"):
            preserve = (preserve_count > 0 and model_counts[entry["model"]] >= preserve_count) or \
                any(material_queues.get(material) in preserve_queues for material, _, _ in entry["geometry"])
            if preserve:
                chunk["preserved"].append(entry)
            else:
                for material, vertices, indices in entry["geometry"]:
                    chunk["geometry"][material].append((vertices, indices))
    output.parent.mkdir(parents=True, exist_ok=True)
    temporary = Path(tempfile.mkdtemp(prefix=output.name+".preparing-", dir=output.parent))
    prefix = output.relative_to(content).as_posix()
    manifest = {"version": VERSION, "fullDistance": args.full_distance, "proxySwitchDistance": args.proxy_switch_distance,
                "proxyDistance": args.proxy_distance,
                "hysteresis": args.hysteresis, "maxConcurrentLoads": 2, "maxPublicationsPerFrame": 1, "chunks": []}
    try:
        for cell, chunk in sorted(chunks.items()):
            name = f"cell-{cell[0]}-{cell[1]}"
            key = prefix + "/" + name
            origin = (chunk["min"] + chunk["max"])/2
            proxies = []
            far_proxies = []
            before = after = far_after = 0
            for material, parts in sorted(chunk["geometry"].items()):
                vertices = np.concatenate([part[0] for part in parts])
                indices = np.concatenate([part[1] + sum(len(p[0]) for p in parts[:i]) for i, part in enumerate(parts)])
                vertices[:, :3] -= origin
                before += len(indices)//3
                reduced_vertices, reduced_indices = simplifier.reduce(vertices, indices, args.ratio, args.error)
                after += len(reduced_indices)//3
                proxies.append((material, reduced_vertices, reduced_indices))
                far_vertices, far_indices = simplifier.reduce(vertices, indices, args.far_ratio, args.far_error)
                far_after += len(far_indices)//3
                far_proxies.append((material, far_vertices, far_indices))
            preserved = chunk["preserved"]
            preserved_triangles = sum(len(indices)//3 for entry in preserved for _, _, indices in entry["geometry"])
            preserved_models = {entry["model"] for entry in preserved}
            preserved_materials = {material for entry in preserved for material in entry["materials"]}
            stats["preservedInstancePrefabs"] += len(preserved)
            stats["preservedInstanceTriangles"] += preserved_triangles
            stats["pureInstanceChunks"] += not proxies
            representations = {}
            for suffix, geometry in (("proxy", proxies), ("proxyFar", far_proxies)):
                proxy_prefabs = [retained_instance_prefab(entry["prefab"], key+"/"+suffix+"-instance/"+
                    entry["prefab"]["gameObjects"][0]["instanceId"]) for entry in preserved]
                representation_models = set(preserved_models)
                representation_materials = set(preserved_materials)
                if geometry:
                    proxy_name = name + "." + suffix + ".hlod.glb"
                    reuse_path = args.reuse_from/proxy_name if args.reuse_from else None
                    if write_glb(temporary/proxy_name, geometry, reuse_path):
                        stats["reusedGeometryFiles"] += 1
                        stats["reusedGeometryBytes"] += (temporary/proxy_name).stat().st_size
                    proxy_model = asset_id(key+"/"+suffix+"-model")
                    write_yaml(temporary/(proxy_name+".asset"), {"assetInfoType": "Sailor::ModelAssetInfo",
                        "fileId": proxy_model, "filename": proxy_name, "bShouldGenerateMaterials": False,
                        "bShouldBatchByMaterial": True, "bShouldKeepCpuBuffers": chunk["keepCpuBuffers"] or args.path_tracing,
                        "bGenerateBLAS": chunk["generateBLAS"] or args.path_tracing,
                        "bGenerateLods": False, "unitScale": 1, "materials": [m for m, _, _ in geometry], "animations": None})
                    proxy_prefabs.append(mesh_prefab(name+" "+suffix+" HLOD", proxy_model, key+"/"+suffix+"-object", origin.tolist()))
                    representation_models.add(proxy_model)
                    representation_materials.update(material for material, _, _ in geometry)
                proxy_world = write_world(temporary/(name+"."+suffix+".world"),
                    {"name": name+" "+suffix+" HLOD", "prefabs": proxy_prefabs}, key+"/"+suffix+"-world")
                representations[suffix] = {"world": proxy_world, "models": sorted(representation_models),
                                           "materials": sorted(representation_materials)}
            near = write_world(temporary/(name+".full.world"), {"name": name+" full", "prefabs": chunk["prefabs"]}, key+"/full-world")
            manifest["chunks"].append({"name": name, "min": chunk["min"].tolist(), "max": chunk["max"].tolist(),
                "full": {"world": near, "models": sorted(chunk["models"]), "materials": sorted(chunk["materials"])},
                **representations})
            stats["sourceTriangles"] += before + preserved_triangles
            stats["proxyTriangles"] += after + preserved_triangles
            stats["farProxyTriangles"] += far_after + preserved_triangles
            stats["chunks"].append({"name": name, "prefabs": len(chunk["prefabs"]), "sourceTriangles": before + preserved_triangles,
                                     "proxyTriangles": after + preserved_triangles, "farProxyTriangles": far_after + preserved_triangles,
                                     "materialBatches": len(proxies), "preservedInstances": len(preserved),
                                     "preservedInstanceModels": len(preserved_models), "preservedInstanceTriangles": preserved_triangles,
                                     "solidSourceTriangles": before, "solidProxyTriangles": after, "solidFarProxyTriangles": far_after,
                                     "generateBLAS": chunk["generateBLAS"] or args.path_tracing,
                                     "keepCpuBuffers": chunk["keepCpuBuffers"] or args.path_tracing})
            print(f"{name}: {len(chunk['prefabs'])} roots; {before+preserved_triangles} -> "
                  f"{after+preserved_triangles} -> {far_after+preserved_triangles} triangles; "
                  f"{len(preserved)} source instances retained", flush=True)
        identity = object_id(prefix+"/controller")
        resident.append({"gameObjects": [{"name": "World chunk streaming", "mobilityType": "Stationary",
            "position": [0, 0, 0, 1], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1, 1],
            "parentIndex": 4294967295, "instanceId": identity, "components": [0]}],
            "components": [{"typename": "Sailor::WorldStreamingComponent", "overrideProperties": {
                "manifestPath": prefix+"/chunks.yaml", "fileId": "NullFileId",
                "instanceId": uuid.uuid5(NAMESPACE, prefix+"/controller-component").hex.upper()+"_"+identity}}]})
        streamed = dict(world, name=world.get("name", "World")+" streamed", prefabs=resident)
        write_world(temporary/"Streamed.world", streamed, prefix+"/streamed-world")
        write_yaml(temporary/"chunks.yaml", manifest)
        stats["preservedInstanceModels"] = len({entry["model"] for chunk in chunks.values() for entry in chunk["preserved"]})
        stats["solidSourceTriangles"] = sum(chunk["solidSourceTriangles"] for chunk in stats["chunks"])
        stats["solidProxyTriangles"] = sum(chunk["solidProxyTriangles"] for chunk in stats["chunks"])
        stats["solidFarProxyTriangles"] = sum(chunk["solidFarProxyTriangles"] for chunk in stats["chunks"])
        stats["residentPrefabs"] = len(resident)-1
        stats["residentReasons"] = dict(reasons)
        stats["proxyTriangleRatio"] = stats["proxyTriangles"]/stats["sourceTriangles"]
        stats["farProxyTriangleRatio"] = stats["farProxyTriangles"]/stats["sourceTriangles"]
        (temporary/"preparation-report.json").write_text(json.dumps(stats, indent=2)+"\n")
        os.replace(temporary, output)
    except BaseException:
        # Preserve the preparation directory for diagnosis; never remove source data.
        print(f"Preparation incomplete; temporary output retained: {temporary}", flush=True)
        raise
    return stats


def arguments():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--world", type=Path, required=True)
    parser.add_argument("--content", type=Path, required=True)
    parser.add_argument("--engine-content", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--simplifier", type=Path, required=True)
    parser.add_argument("--reuse-from", type=Path,
                        help="hardlink byte-identical regenerated GLBs from a previous immutable preparation")
    parser.add_argument("--path-tracing", action="store_true",
                        help="retain CPU geometry and generate BLAS for both prepared HLOD levels")
    parser.add_argument("--cell-size", type=float, default=128)
    parser.add_argument("--ratio", type=float, default=0.25)
    parser.add_argument("--error", type=float, default=0.002)
    parser.add_argument("--far-ratio", type=float, default=0.1)
    parser.add_argument("--far-error", type=float, default=0.008)
    parser.add_argument("--full-distance", type=float, default=256)
    parser.add_argument("--proxy-switch-distance", type=float, default=768)
    parser.add_argument("--proxy-distance", type=float, default=1600)
    parser.add_argument("--hysteresis", type=float, default=48)
    parser.add_argument("--resident-name-prefix", action="append", default=[],
                        help="keep project-owned gameplay/physics meshes resident even if mesh-only")
    parser.add_argument("--preserve-instancing-min-count", type=int, default=0,
                        help="keep source instances and runtime LODs inside both proxy tiers when a model repeats this many times; zero disables")
    parser.add_argument("--preserve-render-queue", action="append", default=[], choices=["Opaque", "Masked", "Transparent"],
                        help="keep source instances using this effective material render queue instead of merging; opt-in and repeatable")
    return parser.parse_args()


if __name__ == "__main__":
    print(json.dumps(prepare(arguments()), indent=2))
