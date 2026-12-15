"""Exercise the shipped engine's headless workspace/archive commands."""
from __future__ import annotations

import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
import uuid
import zipfile


ENGINE = Path(sys.argv.pop(1)).resolve()


class ArchiveCommandLineTests(unittest.TestCase):
    def test_compiled_release_version_without_starting_renderer(self) -> None:
        expected = (Path(__file__).resolve().parents[1] / "VERSION").read_text(encoding="utf-8").strip()
        result = self.run_engine("--version")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.strip(), f"Sailor Engine {expected}")

    def run_engine(self, *arguments: object) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(ENGINE), *(str(argument) for argument in arguments)],
            capture_output=True, text=True, encoding="utf-8", timeout=20,
        )

    def test_archive_options_and_utf8_paths(self) -> None:
        with tempfile.TemporaryDirectory(prefix="sailor-cli-") as temporary:
            root = Path(temporary)
            source = root / "source Я 船"
            source.mkdir()
            (source / "empty directory").mkdir()
            payload = bytes(range(256)) * 1024
            name = "payload Я 船.bin"
            (source / name).write_bytes(payload)
            timestamp = (source / name).stat().st_mtime_ns
            for mode in ("stored", "fastest", "balanced", "smallest"):
                with self.subTest(mode=mode):
                    output = root / f"game {mode} Я.zip"
                    result = self.run_engine("--pack-assets", source, output, mode)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    with zipfile.ZipFile(output) as archive:
                        self.assertIsNone(archive.testzip())
                        self.assertEqual(archive.read(name), payload)
                        self.assertTrue(archive.getinfo("empty directory/").is_dir())
                        expected = zipfile.ZIP_STORED if mode == "stored" else zipfile.ZIP_DEFLATED
                        self.assertEqual(archive.getinfo(name).compress_type, expected)
                        index = json.loads(archive.read(".sailor-files.json"))
                        self.assertEqual(index["schemaVersion"], 1)
                        self.assertEqual(index["files"][name], {"size": len(payload), "modifiedUnixNs": timestamp})
                    original = output.read_bytes()
                    repeated = self.run_engine("--pack-assets", source, output, mode)
                    self.assertNotEqual(repeated.returncode, 0)
                    self.assertEqual(output.read_bytes(), original)
            invalid = root / "invalid.zip"
            self.assertNotEqual(self.run_engine("--pack-assets", source, invalid, "unknown").returncode, 0)
            self.assertFalse(invalid.exists())
            self.assertNotEqual(self.run_engine("--pack-assets", source).returncode, 0)

    def test_describe_workspace_without_starting_renderer(self) -> None:
        with tempfile.TemporaryDirectory(prefix="sailor-describe-") as temporary:
            root = Path(temporary) / "game Я"
            (root / "Content").mkdir(parents=True)
            result = self.run_engine("--describe-workspace", root)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            description = json.loads(result.stdout)
            self.assertEqual(description["schemaVersion"], 1)
            self.assertTrue(description["legacy"])
            self.assertEqual(Path(description["content"]).resolve(), (root / "Content").resolve())
            self.assertEqual(Path(description["engineContent"]).resolve(), (root / "Content").resolve())
            self.assertNotEqual(self.run_engine("--describe-workspace").returncode, 0)

    def test_game_asset_preparation_checks_the_selected_world_without_rewriting_it(self) -> None:
        with tempfile.TemporaryDirectory(prefix="sailor-prepare-world-") as temporary:
            root = Path(temporary)
            content = root / "Content"
            content.mkdir()
            scene = content / "Startup.world"
            source = b"name: Startup\nprefabs: []\n"
            scene.write_bytes(source)
            args = ("--prepare-game-assets", "--workspace", root, "--world", scene.name)
            prepared = self.run_engine(*args)
            self.assertEqual(prepared.returncode, 0, prepared.stdout + prepared.stderr)
            self.assertEqual(scene.read_bytes(), source)
            scene.write_text("name: Broken\nprefabs: invalid\n", encoding="utf-8")
            failed = self.run_engine(*args)
            self.assertNotEqual(failed.returncode, 0)
            self.assertIn(scene.name, failed.stdout + failed.stderr)

    def test_each_bundle_loads_its_own_catalog_and_merges_by_file_id(self) -> None:
        with tempfile.TemporaryDirectory(prefix="sailor-catalog-") as temporary:
            game = Path(temporary)
            archives = []
            manifest = game / "GamePackage.json"
            for index, mode in enumerate(("stored", "fastest", "balanced", "smallest")):
                source = game / f"source-{index}"
                content = source / "Content"
                content.mkdir(parents=True)
                name = f"Scene{index}.world"
                (content / name).write_text(f"name: Game{index}\nprefabs: []\n", encoding="utf-8")
                prepare = self.run_engine("--prepare-game-assets", "--write-asset-catalog", "--workspace", source)
                self.assertEqual(prepare.returncode, 0, prepare.stdout + prepare.stderr)
                self.assertFalse((source / "assets.yaml").exists())
                catalog = (content / "assets.yaml").read_bytes()
                self.assertIn(name.encode(), catalog)
                # No sidecar is available to rescue a runtime that still scans.
                (content / (name + ".asset")).unlink()
                bundle = game / f"part{index}.bundle"
                packed = self.run_engine("--pack-assets", content, bundle, mode)
                self.assertEqual(packed.returncode, 0, packed.stdout + packed.stderr)
                with zipfile.ZipFile(bundle) as archive:
                    self.assertEqual(archive.read("assets.yaml"), catalog)
                    self.assertEqual(archive.getinfo("assets.yaml").compress_type,
                                     zipfile.ZIP_STORED if mode == "stored" else zipfile.ZIP_DEFLATED)
                archives.append({"root": f"Bundles/Part{index}" if index else "Content", "file": bundle.name})
            def validate(scene):
                manifest.write_text(json.dumps({"packageVersion": 1, "packageId": uuid.uuid4().hex,
                                                "archives": archives, "initialCache": None}), encoding="utf-8")
                return self.run_engine("--validate-asset-catalog", "--workspace", game, "--world", scene)
            for index in range(len(archives)):
                result = validate(f"Scene{index}.world")
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            archives.append({"root": "Bundles/Conflict", "file": archives[0]["file"]})
            duplicate = validate("Scene0.world")
            self.assertNotEqual(duplicate.returncode, 0)
            self.assertIn("Duplicate FileId", duplicate.stdout + duplicate.stderr)

    def test_validation_catches_a_missing_streamed_payload(self) -> None:
        with tempfile.TemporaryDirectory(prefix="sailor-incomplete-") as temporary:
            root = Path(temporary)
            content = root / "Source" / "Content"
            content.mkdir(parents=True)
            for name in ("Start.world", "Later.world"):
                (content / name).write_text("name: Scene\nprefabs: []\n", encoding="utf-8")
            prepared = self.run_engine("--prepare-game-assets", "--write-asset-catalog", "--workspace", content.parent)
            self.assertEqual(prepared.returncode, 0, prepared.stdout + prepared.stderr)
            (content / "Later.world").unlink()
            packed = self.run_engine("--pack-assets", content, root / "Content.bundle", "balanced")
            self.assertEqual(packed.returncode, 0, packed.stdout + packed.stderr)
            (root / "GamePackage.json").write_text(json.dumps({"packageVersion": 1, "packageId": uuid.uuid4().hex,
                "archives": [{"root": "Content", "file": "Content.bundle"}], "initialCache": None}), encoding="utf-8")
            result = self.run_engine("--validate-asset-catalog", "--workspace", root, "--world", "Start.world")
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("Missing package asset", result.stdout + result.stderr)
            self.assertIn("Later.world", result.stdout + result.stderr)

    def test_catalog_is_required_only_in_a_package(self) -> None:
        with tempfile.TemporaryDirectory(prefix="sailor-loose-") as temporary:
            root = Path(temporary)
            content = root / "Content"
            content.mkdir()
            (content / "assets.yaml").write_text("broken", encoding="utf-8")
            (content / "New.world").write_text("name: New\nprefabs: []\n", encoding="utf-8")
            scan = self.run_engine("--prepare-game-assets", "--workspace", root)
            self.assertEqual(scan.returncode, 0, scan.stdout + scan.stderr)
            self.assertTrue((content / "New.world.asset").is_file())
            (root / "GamePackage.json").write_text(json.dumps({"packageVersion": 1, "packageId": uuid.uuid4().hex,
                "archives": [], "initialCache": None}), encoding="utf-8")
            for data in ("version: 99\nassets: {}", None):
                if data:
                    (content / "assets.yaml").write_text(data, encoding="utf-8")
                else:
                    (content / "assets.yaml").unlink()
                result = self.run_engine("--validate-asset-catalog", "--workspace", root)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("assets.yaml", result.stdout + result.stderr)

    def test_game_assets_are_prepared_without_starting_renderer(self) -> None:
        with tempfile.TemporaryDirectory(prefix="sailor-prepare-") as temporary:
            root = Path(temporary)
            content = root / "Content"
            content.mkdir()
            model = content / "model Я.gltf"
            model.write_text(json.dumps({"asset": {"version": "2.0"}, "materials": [{"name": "Test material"}]}), encoding="utf-8")
            result = self.run_engine("--prepare-game-assets", "--workspace", root)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertTrue(model.with_suffix(".gltf.asset").is_file())
            self.assertTrue(any(content.rglob("*.mat")), "glTF materials must exist before sealing the package")
            saved_metadata = model.with_suffix(".gltf.asset").read_bytes()
            repeated = self.run_engine("--prepare-game-assets", "--workspace", root)
            self.assertEqual(repeated.returncode, 0, repeated.stdout + repeated.stderr)
            self.assertEqual(model.with_suffix(".gltf.asset").read_bytes(), saved_metadata)
            bad = content / "bad.txt.asset"
            bad.write_text("invalid metadata", encoding="utf-8")
            rejected = self.run_engine("--prepare-game-assets", "--workspace", root)
            self.assertNotEqual(rejected.returncode, 0)
            self.assertIn("Invalid asset metadata", rejected.stdout + rejected.stderr)
            self.assertEqual(bad.read_text(encoding="utf-8"), "invalid metadata")
            bad.unlink()
            model.write_text("not glTF", encoding="utf-8")
            self.assertNotEqual(self.run_engine("--prepare-game-assets", "--workspace", root).returncode, 0)

    def test_initial_cache_is_an_explicit_subset(self) -> None:
        with tempfile.TemporaryDirectory(prefix="sailor-cache-cli-") as temporary:
            root = Path(temporary)
            workspace = root / "project Я"
            (workspace / "Content").mkdir(parents=True)
            cache = workspace / "Cache"
            (cache / "Lods").mkdir(parents=True)
            (cache / "Lods" / "mesh.bin").write_bytes(b"lod payload")
            (cache / "AssetCache.yaml").write_text("private absolute source paths", encoding="utf-8")
            (cache / "EditorSettings.yaml").write_text("private editor state", encoding="utf-8")
            output = root / "cache Я.zip"
            result = self.run_engine("--pack-cache", workspace, output, "balanced")
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            with zipfile.ZipFile(output) as archive:
                self.assertEqual(archive.read("Lods/mesh.bin"), b"lod payload")
                self.assertNotIn("AssetCache.yaml", archive.namelist())
                self.assertNotIn("EditorSettings.yaml", archive.namelist())
                self.assertIsNone(archive.testzip())
            original = output.read_bytes()
            self.assertNotEqual(self.run_engine("--pack-cache", workspace, output, "balanced").returncode, 0)
            self.assertEqual(output.read_bytes(), original)
            (cache / "ShaderCache.yaml").write_text("invalid envelope", encoding="utf-8")
            invalid = root / "invalid.zip"
            self.assertNotEqual(self.run_engine("--pack-cache", workspace, invalid, "stored").returncode, 0)
            self.assertFalse(invalid.exists())

    def test_loose_copy_retains_exact_native_revisions(self) -> None:
        import os
        with tempfile.TemporaryDirectory(prefix="sailor-copy-") as temporary:
            root = Path(temporary)
            source = root / "source Я"
            (source / "empty directory").mkdir(parents=True)
            asset = source / "payload Я.bin"
            asset.write_bytes(bytes(range(256)) * 1024)
            os.utime(asset, ns=(1_700_000_000_123_456_789, 1_700_000_000_123_456_789))
            timestamp = asset.stat().st_mtime_ns
            output = root / "output Я"
            result = self.run_engine("--copy-assets", source, output)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual((output / asset.name).read_bytes(), asset.read_bytes())
            self.assertEqual((output / asset.name).stat().st_mtime_ns, timestamp)
            self.assertTrue((output / "empty directory").is_dir())
            self.assertNotEqual(self.run_engine("--copy-assets", source, output).returncode, 0)
            self.assertEqual((output / asset.name).read_bytes(), asset.read_bytes())
            self.assertNotEqual(self.run_engine("--copy-assets", source, source / "nested").returncode, 0)
            self.assertFalse((source / "nested").exists())
            try:
                (source / "link").symlink_to(asset)
            except OSError:
                return  # Windows may not grant symlink creation to the test user.
            rejected = root / "rejected"
            self.assertNotEqual(self.run_engine("--copy-assets", source, rejected).returncode, 0)
            self.assertFalse(rejected.exists())

    def test_read_only_source_assets_make_writable_export_copies(self) -> None:
        import stat
        with tempfile.TemporaryDirectory(prefix="sailor-readonly-copy-") as temporary:
            root = Path(temporary)
            source = root / "source"
            source.mkdir()
            asset = source / "readonly.bin"
            asset.write_bytes(b"original")
            asset.chmod(stat.S_IREAD)
            try:
                output = root / "output"
                copied = self.run_engine("--copy-assets", source, output)
                self.assertEqual(copied.returncode, 0, copied.stdout + copied.stderr)
                (output / asset.name).write_bytes(b"imported copy")
                self.assertEqual(asset.read_bytes(), b"original")
                try:
                    (source / "link").symlink_to(asset)
                except OSError:
                    return
                rejected = root / "rejected"
                self.assertNotEqual(self.run_engine("--copy-assets", source, rejected).returncode, 0)
                self.assertFalse(rejected.exists())
            finally:
                asset.chmod(stat.S_IREAD | stat.S_IWRITE)


if __name__ == "__main__":
    unittest.main()
