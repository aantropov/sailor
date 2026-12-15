"""Exercise the shipped engine's headless workspace/archive commands."""
from __future__ import annotations

import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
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
