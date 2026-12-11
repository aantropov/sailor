#!/usr/bin/env python3
"""Behavioral round-trip tests; pass the built simplifier shared library."""
import argparse
import copy
import json
from pathlib import Path
import tempfile

import numpy as np
import yaml

from prepare_world_chunks import Gltf, asset_id, mesh_prefab, prepare, write_glb, write_yaml


def run(library):
    with tempfile.TemporaryDirectory(prefix="sailor-chunks-") as temporary:
        content = Path(temporary)/"Content"
        content.mkdir()
        size = 16
        positions = np.array([[300+x, 0, 20+z] for z in range(size+1) for x in range(size+1)], dtype=np.float32)
        vertices = np.column_stack((positions, np.tile((0, 1, 0), (len(positions), 1)),
                                    positions[:, [0, 2]]/16, np.ones((len(positions), 4)))).astype(np.float32)
        faces = []
        for z in range(size):
            for x in range(size):
                i = z*(size+1)+x
                faces.extend((i, i+size+1, i+1, i+1, i+size+1, i+size+2))
        indices = np.array(faces, dtype=np.uint32)
        material = asset_id("test/material")
        model = asset_id("test/model")
        source = content/"BakedGrid.glb"
        write_glb(source, [(material, vertices, indices)])
        write_yaml(Path(str(source)+".asset"), {"fileId": model, "materials": [material], "unitScale": 1,
                                               "bGenerateBLAS": False, "bShouldKeepCpuBuffers": False})
        static = mesh_prefab("Static baked surface", model, "test/static")
        dynamic = copy.deepcopy(mesh_prefab("Moving object", model, "test/moving"))
        dynamic["gameObjects"][0]["mobilityType"] = "Dynamic"
        parked = mesh_prefab("Parked sedan", model, "test/parked")
        physics = mesh_prefab("Collider owner", model, "test/physics")
        physics["components"].append({"typename": "Sailor::CollisionShapeComponent", "overrideProperties": {}})
        world = content/"Source.world"
        document = {"name": "Chunk preparation test", "prefabs": [static, dynamic, parked, physics]}
        write_yaml(world, document)
        original = world.read_bytes()
        args = argparse.Namespace(world=world, content=content, engine_content=None, output=content/"Prepared",
            simplifier=library, cell_size=128, ratio=0.25, error=0.002, full_distance=256,
            proxy_switch_distance=768, proxy_distance=1600, far_ratio=0.1, far_error=0.008,
            hysteresis=48, resident_name_prefix=["Parked"], reuse_from=None, path_tracing=False)
        report = prepare(args)
        assert world.read_bytes() == original, "preparation must preserve source bytes"
        assert report["streamedPrefabs"] == 1 and report["residentPrefabs"] == 3
        assert report["proxyTriangles"] < report["sourceTriangles"]
        manifest = yaml.safe_load((args.output/"chunks.yaml").read_text())
        assert len(manifest["chunks"]) == 1
        chunk = manifest["chunks"][0]
        assert chunk["name"] == "cell-2-0", "assign baked geometry from actual bounds, not zero actor origin"
        assert chunk["min"] == [300.0, 0.0, 20.0] and chunk["max"] == [316.0, 0.0, 36.0]
        full = yaml.safe_load((args.output/(chunk["name"]+".full.world")).read_text())
        assert full["prefabs"] == [static], "full detail preserves original objects and IDs exactly"
        streamed = yaml.safe_load((args.output/"Streamed.world").read_text())
        assert streamed["prefabs"][:3] == [dynamic, parked, physics], "gameplay and collision owners remain resident"
        proxy = yaml.safe_load((args.output/(chunk["name"]+".proxy.world")).read_text())
        assert proxy["prefabs"][0]["gameObjects"][0]["instanceId"] != static["gameObjects"][0]["instanceId"]
        meta = yaml.safe_load((args.output/(chunk["name"]+".proxy.hlod.glb.asset")).read_text())
        assert meta["materials"] == [material] and meta["bGenerateLods"] is False
        assert meta["bGenerateBLAS"] is False and meta["bShouldKeepCpuBuffers"] is False
        actor = proxy["prefabs"][0]["gameObjects"][0]
        from prepare_world_chunks import trs
        geometry = Gltf(args.output/(chunk["name"]+".proxy.hlod.glb")).geometry(trs(actor["position"]), meta)
        assert len(geometry) == 1 and geometry[0][0] == material
        _, reduced, reduced_indices = geometry[0]
        triangles = reduced[reduced_indices.reshape(-1, 3), :3]
        area = np.linalg.norm(np.cross(triangles[:, 1]-triangles[:, 0], triangles[:, 2]-triangles[:, 0]), axis=1).sum()/2
        assert np.isclose(area, size*size), "simplification must preserve surface coverage, not drop triangles"
        assert np.allclose(reduced[:, 3:6], (0, 1, 0)) and np.allclose(reduced[:, 8:12], 1)
        assert reduced_indices.max() < len(reduced) and np.isfinite(reduced).all()
        far_meta = yaml.safe_load((args.output/(chunk["name"]+".proxyFar.hlod.glb.asset")).read_text())
        far_world = yaml.safe_load((args.output/(chunk["name"]+".proxyFar.world")).read_text())
        far_actor = far_world["prefabs"][0]["gameObjects"][0]
        far_geometry = Gltf(args.output/(chunk["name"]+".proxyFar.hlod.glb")).geometry(trs(far_actor["position"]), far_meta)
        _, far_vertices, far_indices = far_geometry[0]
        assert len(far_indices) <= len(reduced_indices)
        far_triangles = far_vertices[far_indices.reshape(-1, 3), :3]
        far_area = np.linalg.norm(np.cross(far_triangles[:, 1]-far_triangles[:, 0], far_triangles[:, 2]-far_triangles[:, 0]), axis=1).sum()/2
        assert np.isclose(far_area, area), "second HLOD must also preserve surface coverage"
        assert len({chunk[k]["world"] for k in ("full", "proxy", "proxyFar")}) == 3
        copy_args = copy.copy(args)
        copy_args.output = content/"PreparedNext"
        copy_args.reuse_from = args.output
        reused_report = prepare(copy_args)
        assert reused_report["reusedGeometryFiles"] == 2 and reused_report["reusedGeometryBytes"] > 0
        for suffix in ("proxy", "proxyFar"):
            filename = chunk["name"]+"."+suffix+".hlod.glb"
            assert (args.output/filename).stat().st_ino == (copy_args.output/filename).stat().st_ino
            previous_meta = yaml.safe_load((args.output/(filename+".asset")).read_text())
            next_meta = yaml.safe_load((copy_args.output/(filename+".asset")).read_text())
            assert previous_meta["fileId"] != next_meta["fileId"], "generations retain distinct asset identities despite shared immutable bytes"
        null_model = asset_id("test/null-material-model")
        write_glb(content/"NullMapped.glb", [(material, vertices, indices)])
        write_yaml(content/"NullMapped.glb.asset", {"fileId": null_model, "materials": ["NullFileId"], "unitScale": 1})
        overridden = mesh_prefab("Null default with valid override", null_model, "test/null-overridden")
        overridden["components"][0]["overrideProperties"]["overrideMaterials"] = [material]
        missing = mesh_prefab("Null selected material", null_model, "test/null-selected")
        null_world = content/"NullMaterials.world"
        write_yaml(null_world, {"name": "Material mapping", "prefabs": [overridden, missing]})
        null_args = copy.copy(args)
        null_args.world = null_world
        null_args.output = content/"PreparedNull"
        null_report = prepare(null_args)
        assert null_report["streamedPrefabs"] == 1 and null_report["residentPrefabs"] == 1
        null_manifest = yaml.safe_load((null_args.output/"chunks.yaml").read_text())
        for representation in ("full", "proxy", "proxyFar"):
            assert null_manifest["chunks"][0][representation]["materials"] == [material], "unused null defaults must not poison a valid override's manifest"
        for suffix in ("proxy", "proxyFar"):
            null_meta = yaml.safe_load((null_args.output/(chunk["name"]+"."+suffix+".hlod.glb.asset")).read_text())
            assert null_meta["bGenerateBLAS"] is True and null_meta["bShouldKeepCpuBuffers"] is False, "missing source capability flags must follow engine defaults"
        capability_prefabs = []
        for label, blas, cpu, offset in (("BLAS", True, False, 0), ("CPU", False, True, 512)):
            cap_id = asset_id("test/capability/"+label)
            (content/(label+".glb")).write_bytes(source.read_bytes())
            write_yaml(content/(label+".glb.asset"), {"fileId": cap_id, "materials": [material], "unitScale": 1,
                "bGenerateBLAS": blas, "bShouldKeepCpuBuffers": cpu})
            cap_prefab = mesh_prefab(label, cap_id, "test/capability/"+label)
            cap_prefab["gameObjects"][0]["position"] = [offset, 0, 0, 1]
            capability_prefabs.append(cap_prefab)
        for label, offset in (("BLAS", 1024), ("CPU", 1056)):
            mixed = mesh_prefab("Mixed "+label, asset_id("test/capability/"+label), "test/capability/mixed/"+label)
            mixed["gameObjects"][0]["position"] = [offset, 0, 0, 1]
            capability_prefabs.append(mixed)
        caps_world = content/"Capabilities.world"
        write_yaml(caps_world, {"name": "Capabilities", "prefabs": capability_prefabs})
        caps_args = copy.copy(args)
        caps_args.world = caps_world
        caps_args.output = content/"PreparedCapabilities"
        caps_report = prepare(caps_args)
        assert len(caps_report["chunks"]) == 3
        for cell, blas, cpu in (("cell-2-0", True, False), ("cell-6-0", False, True), ("cell-10-0", True, True)):
            for suffix in ("proxy", "proxyFar"):
                cap_meta = yaml.safe_load((caps_args.output/(cell+"."+suffix+".hlod.glb.asset")).read_text())
                assert cap_meta["bGenerateBLAS"] is blas and cap_meta["bShouldKeepCpuBuffers"] is cpu
        forced_args = copy.copy(args)
        forced_args.output = content/"PreparedPathTracing"
        forced_args.path_tracing = True
        prepare(forced_args)
        for suffix in ("proxy", "proxyFar"):
            forced_meta = yaml.safe_load((forced_args.output/(chunk["name"]+"."+suffix+".hlod.glb.asset")).read_text())
            assert forced_meta["bGenerateBLAS"] is True and forced_meta["bShouldKeepCpuBuffers"] is True
        try:
            prepare(args)
        except ValueError:
            pass
        else:
            raise AssertionError("preparation must reject an existing output directory")
        print(json.dumps({"passed": True, "beforeTriangles": report["sourceTriangles"],
                          "afterTriangles": report["proxyTriangles"], "area": float(area)}))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("simplifier", type=Path)
    run(parser.parse_args().simplifier)
