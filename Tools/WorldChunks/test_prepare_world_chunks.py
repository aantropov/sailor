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
        # Preserve shared/alpha rendering inside chunk ownership, while the
        # remaining solid geometry still goes through both real simplifications.
        local_vertices = vertices.copy()
        local_vertices[:, :3] -= (300, 0, 20)
        reusable_id = asset_id("test/reusable-model")
        reusable_path = content/"Reusable.glb"
        write_glb(reusable_path, [(material, local_vertices, indices)])
        reusable_meta = {"fileId": reusable_id, "materials": [material], "unitScale": 1.5,
                         "bGenerateLods": True, "bGenerateBLAS": True, "bShouldKeepCpuBuffers": True}
        write_yaml(Path(str(reusable_path)+".asset"), reusable_meta)
        reusable_bytes = reusable_path.read_bytes()
        reusable_metadata_bytes = Path(str(reusable_path)+".asset").read_bytes()
        masked = asset_id("test/masked-material")
        transparent = asset_id("test/transparent-material")
        for label, identity, queue in (("Opaque", material, "Opaque"), ("Masked", masked, "Masked"),
                                        ("Transparent", transparent, "Transparent")):
            write_yaml(content/(label+".mat"), {"renderQueue": queue})
            write_yaml(content/(label+".mat.asset"), {"fileId": identity})
        repeated_a = mesh_prefab("Shared rotated", reusable_id, "test/reuse/a", (280, 0, 64))
        repeated_a["gameObjects"][0]["rotation"] = [0, np.sqrt(0.5).item(), 0, np.sqrt(0.5).item()]
        repeated_a["gameObjects"][0]["scale"] = [2, 1, 0.5, 1]
        repeated_b = mesh_prefab("Shared mirrored", reusable_id, "test/reuse/b", (600, 10, 500))
        repeated_b["gameObjects"][0]["rotation"] = [0, 1, 0, 0]
        repeated_b["gameObjects"][0]["scale"] = [-1, 2, 0.75, 1]
        alpha_id = asset_id("test/alpha-override-model")
        write_glb(content/"Alpha.glb", [(material, local_vertices, indices)])
        alpha_meta = {"fileId": alpha_id, "materials": [material], "unitScale": 1,
                      "bGenerateLods": True, "bGenerateBLAS": False, "bShouldKeepCpuBuffers": False}
        write_yaml(content/"Alpha.glb.asset", alpha_meta)
        alpha = mesh_prefab("Unique alpha override", alpha_id, "test/reuse/alpha", (300, 0, 20))
        alpha["components"][0]["overrideProperties"]["overrideMaterials"] = [masked]
        alpha["components"][0]["overrideProperties"]["meshIndex"] = 0
        glass = mesh_prefab("Explicit transparent policy", alpha_id, "test/reuse/glass", (900, 0, 500))
        glass["components"][0]["overrideProperties"]["overrideMaterials"] = [transparent]
        reuse_world = content/"InstancePolicy.world"
        original_prefabs = [static, repeated_a, repeated_b, alpha, glass]
        write_yaml(reuse_world, {"name": "Instancing policy", "prefabs": original_prefabs})
        reuse_source_bytes = reuse_world.read_bytes()
        instance_args = copy.copy(args)
        instance_args.world = reuse_world
        instance_args.output = content/"PreparedInstances"
        instance_args.preserve_instancing_min_count = 2
        instance_args.preserve_render_queue = ["Masked"]
        instance_report = prepare(instance_args)
        assert instance_report["preservedInstancePrefabs"] == 4, "both reusable models meet the count policy independently of queues"
        # Threshold three leaves the alpha/glass pair below the reuse threshold;
        # only effective Masked override is preserved, Transparent remains baked.
        instance_args.preserve_instancing_min_count = 3
        instance_args.output = content/"PreparedQueuePolicy"
        queue_report = prepare(instance_args)
        assert queue_report["preservedInstancePrefabs"] == 1, "render queue must use effective override, not opaque model default"
        instance_args.preserve_render_queue = ["Masked", "Transparent"]
        instance_args.output = content/"PreparedQueuePolicyTransparent"
        assert prepare(instance_args)["preservedInstancePrefabs"] == 2, "Transparent preservation must be an explicit queue opt-in"
        instance_args.preserve_instancing_min_count = 2
        instance_args.preserve_render_queue = ["Masked", "Transparent"]
        instance_args.output = content/"PreparedInstancesExplicit"
        instance_report = prepare(instance_args)
        instance_manifest = yaml.safe_load((instance_args.output/"chunks.yaml").read_text())
        assert instance_report["pureInstanceChunks"] == 2
        assert instance_report["streamedPrefabs"] == len(original_prefabs)
        assert instance_report["residentPrefabs"] == 0 and instance_report["sourceTriangles"] == 5*len(indices)//3
        originals_by_name = {p["gameObjects"][0]["name"]: p for p in original_prefabs}
        all_full = []
        seen_actor_ids = {p["gameObjects"][0]["instanceId"] for p in original_prefabs}
        seen_component_ids = {p["components"][0]["overrideProperties"]["instanceId"] for p in original_prefabs}
        for item in instance_manifest["chunks"]:
            full_doc = yaml.safe_load((instance_args.output/(item["name"]+".full.world")).read_text())
            all_full.extend(full_doc["prefabs"])
            chunk_report = next(r for r in instance_report["chunks"] if r["name"] == item["name"])
            if chunk_report["solidSourceTriangles"]:
                assert chunk_report["solidProxyTriangles"] < chunk_report["solidSourceTriangles"]
                assert chunk_report["solidFarProxyTriangles"] <= chunk_report["solidProxyTriangles"]
            else:
                assert chunk_report["proxyTriangles"] == chunk_report["sourceTriangles"], "pure-instance chunks must not claim baked reduction"
            for suffix in ("proxy", "proxyFar"):
                representation = item[suffix]
                proxy_doc = yaml.safe_load((instance_args.output/(item["name"]+"."+suffix+".world")).read_text())
                declared_models = set(representation["models"])
                declared_materials = set(representation["materials"])
                for prefab in proxy_doc["prefabs"]:
                    actor = prefab["gameObjects"][0]
                    props = prefab["components"][0]["overrideProperties"]
                    assert actor["instanceId"] not in seen_actor_ids
                    assert props["instanceId"] not in seen_component_ids
                    seen_actor_ids.add(actor["instanceId"])
                    seen_component_ids.add(props["instanceId"])
                    assert props["model"]["fileId"] in declared_models
                    original = originals_by_name.get(actor["name"])
                    if original:
                        expected = copy.deepcopy(original)
                        expected["gameObjects"][0]["instanceId"] = actor["instanceId"]
                        expected["components"][0]["overrideProperties"]["instanceId"] = props["instanceId"]
                        assert prefab == expected, "retained instance preserves exact source TRS, mesh selection and material overrides"
                        model_meta = reusable_meta if props["model"]["fileId"] == reusable_id else alpha_meta
                        effective = dict(model_meta, materials=props.get("overrideMaterials", model_meta["materials"]))
                        model_path = reusable_path if props["model"]["fileId"] == reusable_id else content/"Alpha.glb"
                        geometry = Gltf(model_path).geometry(trs(actor["position"], actor["rotation"], actor["scale"]), effective, props.get("meshIndex", -1))
                        source_actor = original["gameObjects"][0]
                        expected_geometry = Gltf(model_path).geometry(trs(source_actor["position"], source_actor["rotation"], source_actor["scale"]), effective, props.get("meshIndex", -1))
                        for (actual_mat, actual_v, actual_i), (expected_mat, expected_v, expected_i) in zip(geometry, expected_geometry):
                            assert actual_mat == expected_mat and actual_mat in declared_materials
                            assert np.array_equal(actual_v, expected_v) and np.array_equal(actual_i, expected_i)
                            assert np.all(actual_v[:, :3].min(axis=0) >= np.array(item["min"])-1e-4)
                            assert np.all(actual_v[:, :3].max(axis=0) <= np.array(item["max"])+1e-4)
                        assert set(model_meta["materials"]) <= declared_materials, "unused source defaults remain declared for runtime dependency validation"
                    else:
                        metadata = yaml.safe_load((instance_args.output/(item["name"]+"."+suffix+".hlod.glb.asset")).read_text())
                        geometry = Gltf(instance_args.output/(item["name"]+"."+suffix+".hlod.glb")).geometry(trs(actor["position"]), metadata)
                        assert sum(len(indices)//3 for _, _, indices in geometry) == chunk_report["solidProxyTriangles" if suffix == "proxy" else "solidFarProxyTriangles"]
                        assert metadata["materials"] == [material] and metadata["bGenerateBLAS"] and metadata["bShouldKeepCpuBuffers"]
                        for _, reduced_v, reduced_i in geometry:
                            assert reduced_i.max() < len(reduced_v)
                            assert np.allclose(reduced_v[:, 6:8], reduced_v[:, [0, 2]]/16)
                if not chunk_report["solidSourceTriangles"]:
                    assert not (instance_args.output/(item["name"]+"."+suffix+".hlod.glb")).exists()
        assert sorted(all_full, key=lambda p:p["gameObjects"][0]["name"]) == sorted(original_prefabs, key=lambda p:p["gameObjects"][0]["name"])
        assert reuse_world.read_bytes() == reuse_source_bytes and reusable_path.read_bytes() == reusable_bytes
        assert Path(str(reusable_path)+".asset").read_bytes() == reusable_metadata_bytes, "source runtime LOD and independent CPU/BLAS capabilities stay unchanged"
        invalid_material = copy.deepcopy(repeated_a)
        invalid_material["gameObjects"][0]["name"] = "Bad unused override remains resident"
        invalid_material["components"][0]["overrideProperties"]["overrideMaterials"] = [material, "not-a-file-id"]
        invalid_world = content/"InvalidPreservedMaterial.world"
        write_yaml(invalid_world, {"name": "Invalid identity", "prefabs": [static, invalid_material]})
        invalid_material_args = copy.copy(instance_args)
        invalid_material_args.world = invalid_world
        invalid_material_args.output = content/"PreparedInvalidMaterial"
        invalid_report = prepare(invalid_material_args)
        assert invalid_report["residentPrefabs"] == 1 and invalid_report["streamedPrefabs"] == 1
        assert yaml.safe_load((invalid_material_args.output/"Streamed.world").read_text())["prefabs"][0] == invalid_material
        invalid_args = copy.copy(instance_args)
        invalid_args.output = content/"InvalidInstancePolicy"
        invalid_args.preserve_instancing_min_count = 1
        try:
            prepare(invalid_args)
        except ValueError:
            pass
        else:
            raise AssertionError("count one would preserve everything, not reusable instancing")
        assert not invalid_args.output.exists()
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
