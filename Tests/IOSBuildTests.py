"""Exercise the iPhone package builder with the native Sailor asset tool."""
from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import plistlib
import struct
import subprocess
import sys
import tempfile
import unittest
import zipfile
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import build_ios
from Exec.iOS import Bundle, TextureCook, VertexColors


ENGINE = Path(sys.argv.pop(1)).resolve()


class IOSBuildTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="sailor-ios-")
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.app = self.root / "Test.app"
        self.app.mkdir()
        self.metadata = self.root / "metadata"
        self.cache = self.root / "cache"
        self.project = self.root / "Project Я"
        self.content = self.project / "Levels"
        self.content.mkdir(parents=True)
        (self.project / "Source").mkdir()
        (self.project / "SDK/Content").mkdir(parents=True)
        (self.project / "SDK/Content/Base.world").write_text("name: Base\nprefabs: []\n")
        self.scene = self.content / "Улица.world"
        self.scene.write_text("name: Startup\nprefabs: []\n")
        self.manifest = self.project / "Game.sailor"
        self.manifest.write_text(json.dumps(dict(manifestVersion=1, name="Game", workspaceId="iphone-test",
            enginePath="SDK", engineReferenceKind="installed", contentPath="Levels", sourcePath="Source",
            generatedProjectPath="Generated", cachePath="Cache", logicModuleName="Game")))
        self.profile = self.project / "Platforms/iOS/Player.plist"
        self.profile.parent.mkdir(parents=True)
        self.profile.write_bytes(plistlib.dumps(dict(Version=1, World=self.scene.name, Controls="fps",
            DefaultQuality="Low", ResolutionFactor=1.0, TextureBudgetMiB=128, FPSCap=60, Environment={"TEST": "1"})))
        self.settings = self.project / "ProjectSettings.yaml"
        self.settings.write_text(json.dumps(dict(settingsVersion=1, graphics=dict(defaultQuality="High",
            presets={"High": dict(fpsCap=120), "Low": dict(textureStreamingHysteresisMiB=99, resolutionFactor=0.5)}))))

    def prepare(self, world=None):
        return build_ios.prepare(self.manifest, world, None, self.metadata)

    def stage(self, archive, strip_top_mip=False):
        config = build_ios.prepare(self.manifest, None, None, self.metadata,
                                   'archive' if archive else 'folders', ENGINE, strip_top_mip=strip_top_mip)
        arguments = [sys.executable, "-B", Bundle.__file__, "--app", self.app,
                     "--metadata", self.metadata, "--engine", config["ENGINE_CONTENT"], "--content", self.content]
        if archive:
            arguments.extend(["--tool", ENGINE, "--cache", self.cache])
        subprocess.run(arguments, check=True, timeout=25, cwd=self.root)
        game = self.app / 'Game'
        build_ios.validate_content(game, plistlib.loads((game / 'Player.plist').read_bytes()))
        return game

    def test_target_notices_follow_the_app_across_package_modes(self):
        share = self.root / 'share'
        for port in (*build_ios.NOTICE_PORTS, 'host-tool'):
            folder = share / port
            folder.mkdir(parents=True)
            (folder / 'copyright').write_bytes(f'© {port} v1\r\n'.encode())
        self.prepare()
        for archive in (True, False):
            build_ios.write_dependency_notices(share, self.metadata)
            app_notice = (self.stage(archive) / 'DependencyNotices.txt').read_bytes()
            self.assertNotIn(b'host-tool', app_notice)
            for port in build_ios.NOTICE_PORTS:
                self.assertEqual(app_notice.count((share / port / 'copyright').read_bytes()), 1)
            (share / 'imgui/copyright').write_bytes(b'Updated notice')
        self.assertNotIn(b'imgui v1', app_notice)
        (share / 'glm/copyright').write_bytes(b' ')
        with self.assertRaisesRegex(ValueError, 'glm'):
            build_ios.write_dependency_notices(share, self.metadata)

    def test_profile_applies_only_to_the_packaged_copy(self):
        original = self.settings.read_bytes(), self.manifest.read_bytes()
        self.prepare()
        player = plistlib.loads((self.metadata / "Player.plist").read_bytes())
        self.assertEqual(player["World"], self.scene.name)
        self.assertEqual(player["Controls"], "fps")
        self.assertEqual(player["Environment"], {"TEST": "1"})
        copy = json.loads((self.metadata / "workspace.sailor").read_bytes())
        self.assertEqual((copy["contentPath"], copy["enginePath"]), ("Content", "Engine"))
        graphics = json.loads((self.metadata / "ProjectSettings.yaml").read_bytes())["graphics"]
        self.assertEqual(graphics["defaultQuality"], "Low")
        self.assertEqual(graphics["presets"]["Low"]["textureStreamingHysteresisMiB"], 16)
        self.assertEqual(graphics["presets"]["High"]["fpsCap"], 60)
        self.assertEqual([p["resolutionFactor"] for p in graphics["presets"].values()], [1.0, 1.0])
        self.assertEqual((self.settings.read_bytes(), self.manifest.read_bytes()), original)

    def test_privacy_manifest_merges_player_and_game_reasons_without_overwriting_the_project(self):
        file_api = 'NSPrivacyAccessedAPICategoryFileTimestamp'
        timer_api = 'NSPrivacyAccessedAPICategorySystemBootTime'
        target = self.prepare()['PRIVACY']
        self.assertEqual(target.name, 'PrivacyInfo.xcprivacy')
        self.assertFalse(self.metadata in target.parents)
        source = self.profile.parent / target.name
        self.assertFalse(source.exists())
        entry = dict(NSPrivacyAccessedAPIType=file_api, NSPrivacyAccessedAPITypeReasons=['DDA9.1'])
        user = plistlib.dumps(dict(NSPrivacyAccessedAPITypes=[entry], NSPrivacyTracking=False))
        source.write_bytes(user)
        for _ in range(2):
            merged = plistlib.loads(self.prepare()['PRIVACY'].read_bytes())
            self.assertFalse(merged['NSPrivacyTracking'])
            entries = merged['NSPrivacyAccessedAPITypes']
            self.assertEqual(len(entries), 2)
            self.assertEqual({e['NSPrivacyAccessedAPIType']: e['NSPrivacyAccessedAPITypeReasons'] for e in entries},
                             {file_api: ['DDA9.1', 'C617.1'], timer_api: ['35F9.1']})
            self.assertEqual(source.read_bytes(), user)
        source.write_bytes(plistlib.dumps(dict(NSPrivacyAccessedAPITypes=[entry, entry])))
        with self.assertRaisesRegex(ValueError, 'duplicate'):
            self.prepare()

    def test_application_versions_are_independent_of_player_schema(self):
        default = self.prepare()
        self.assertEqual(default['MARKETING_VERSION'], (build_ios.ROOT / 'VERSION').read_text().strip())
        self.assertEqual(default['BUILD_NUMBER'], '1')
        self.patch_profile(MarketingVersion='1.2.3', BuildNumber='10.11')
        config = self.prepare()
        self.assertEqual(config['MARKETING_VERSION'], '1.2.3')
        self.assertEqual(config['BUILD_NUMBER'], '10.11')
        self.assertEqual(plistlib.loads((self.metadata / 'Player.plist').read_bytes())['Version'], 1)
        for key, value in (('BuildNumber', 10), ('BuildNumber', '42.7.8.9'), ('BuildNumber', 'β'),
                           ('MarketingVersion', '1.0'), ('MarketingVersion', 'v1.2.3')):
            with self.subTest(key=key, value=value), self.assertRaisesRegex(ValueError, key):
                self.patch_profile(MarketingVersion='1.2.3', BuildNumber='11')
                self.patch_profile(**{key: value})
                self.prepare()

    def test_resolution_override_is_optional_and_range_checked(self):
        profile = plistlib.loads(self.profile.read_bytes())
        del profile["ResolutionFactor"]
        self.profile.write_bytes(plistlib.dumps(profile))
        self.prepare()
        graphics = json.loads((self.metadata / "ProjectSettings.yaml").read_bytes())["graphics"]
        self.assertEqual(graphics["presets"]["Low"]["resolutionFactor"], 0.5)
        self.assertNotIn("resolutionFactor", graphics["presets"]["High"])
        for bad in (0.0, 2.1, True, "1.0"):
            with self.subTest(factor=bad), self.assertRaisesRegex(ValueError, "ResolutionFactor"):
                profile["ResolutionFactor"] = bad
                self.profile.write_bytes(plistlib.dumps(profile))
                self.prepare()

    def test_mobile_tiers_share_base_without_overwriting_desktop_or_each_other(self):
        settings = json.loads(self.settings.read_bytes())
        settings["graphics"]["presets"].update(
            Medium={"msaaSamples": 4}, VeryLow={"lodBias": 2, "msaaSamples": 1, "vegetationInstanceBudget": 512})
        self.settings.write_text(json.dumps(settings))
        original = self.settings.read_bytes()
        player = plistlib.loads(self.profile.read_bytes())
        player.update(DefaultQuality="High", BaseQuality="VeryLow", ShadowCascadeResolutions=[2048, 1024],
                      QualityOverrides={"Low": {"LodOffset": 1, "ResolutionFactor": 0.8}})
        self.profile.write_bytes(plistlib.dumps(player))
        self.prepare()
        graphics = json.loads((self.metadata / "ProjectSettings.yaml").read_bytes())["graphics"]
        presets = graphics["presets"]
        self.assertEqual(graphics["defaultQuality"], "High")
        self.assertEqual(presets["High"], presets["VeryLow"])
        self.assertEqual(presets["Medium"], presets["High"])
        self.assertEqual(presets["Medium"]["msaaSamples"], 1)
        self.assertEqual(presets["Medium"]["shadowCascadeResolutions"], [2048, 1024])
        self.assertEqual(presets["Low"], dict(presets["Medium"], lodBias=3, resolutionFactor=0.8))
        self.assertEqual(self.settings.read_bytes(), original)
        for patch in ({"BaseQuality": "Absent"}, {"QualityOverrides": {"Missing": {}}},
                      {"QualityOverrides": {"Low": {"ResolutionFactor": 0.0}}},
                      {"QualityOverrides": {"Low": {"LodOffset": True}}},
                      {"QualityOverrides": {"Low": {"LodOffset": 7}}},
                      {"QualityOverrides": {"Medium": {"Typo": 1}}}):
            with self.subTest(patch=patch), self.assertRaises(ValueError):
                self.profile.write_bytes(plistlib.dumps(dict(player, **patch)))
                self.prepare()

    def test_packaged_shadow_budget(self):
        original = self.settings.read_bytes()
        profile = plistlib.loads(self.profile.read_bytes())
        profile.update(ShadowCascadeResolutions=[2048, 1024], ShadowDistance=128)
        self.profile.write_bytes(plistlib.dumps(profile))
        self.prepare()
        graphics = json.loads((self.metadata / "ProjectSettings.yaml").read_bytes())["graphics"]
        for preset in graphics["presets"].values():
            self.assertEqual(preset["shadowCascadeResolutions"], [2048, 1024])
            self.assertEqual(preset["shadowCascadeCount"], 2)
            self.assertEqual(preset["shadowDistance"], 128)
            self.assertEqual(preset["distantShadowDistance"], 0)
        self.assertEqual(self.settings.read_bytes(), original)
        for key, values in {
            "ShadowCascadeResolutions": ([], [1024] * 6, [0], [16], [16384], [768], [True], [512.0], "1024"),
            "ShadowDistance": (0, 10001, True, "128")
        }.items():
            for value in values:
                with self.subTest(key=key, value=value), self.assertRaisesRegex(ValueError, key):
                    self.profile.write_bytes(plistlib.dumps({**profile, key: value}))
                    self.prepare()

    def test_world_must_resolve_inside_content(self):
        other = self.project / "outside.world"
        other.write_text("name: Outside\n")
        (self.content / "link.world").symlink_to(other)
        for world in ("../outside.world", "link.world", str(self.scene), "missing.world"):
            with self.subTest(world=world), self.assertRaises(ValueError):
                self.prepare(world)
        with self.assertRaises(ValueError):
            list(Bundle.files(self.content))

    def patch_profile(self, **values):
        player = plistlib.loads(self.profile.read_bytes())
        self.profile.write_bytes(plistlib.dumps({**player, **values}))

    def test_player_shortcuts_preserve_order_and_unique_input_keys(self):
        keys = [{"Key": "J", "Label": "Journal"}, {"Key": "4", "Label": "Outil"}]
        self.patch_profile(Shortcuts=keys)
        self.prepare()
        document = plistlib.loads((self.metadata / "Player.plist").read_bytes())
        self.assertEqual(document["Shortcuts"], keys)
        for invalid in ({}, 1, [dict(Key="ESC", Label="Escape")], [{}], [keys[0], keys[0]],
                        [dict(Key="V", Label="  ")], [dict(Key=4, Label="Outil")]):
            with self.subTest(invalid=invalid):
                self.patch_profile(Shortcuts=invalid)
                with self.assertRaisesRegex(ValueError, "hortcut"):
                    self.prepare()
        self.patch_profile(Controls="pointer", Shortcuts=keys)
        with self.assertRaisesRegex(ValueError, "fps"):
            self.prepare()

    @staticmethod
    def image(value, width=9, height=5):
        def chunk(name, data):
            return struct.pack('>I', len(data)) + name + data + struct.pack('>I', zlib.crc32(name + data))

        header = struct.pack('>IIBBBBB', width, height, 8, 6, 0, 0, 0)
        pixels = (b'\0' + bytes([value, 25, 40, 225]) * width) * height
        return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', header) +
                chunk(b'IDAT', zlib.compress(pixels)) + chunk(b'IEND', b''))

    @staticmethod
    def texture(name, uid, **options):
        info = dict(assetInfoType='Sailor::TextureAssetInfo', fileId=uid, filename=name,
                    bShouldGenerateMips=True, bShouldKeepCpuBuffers=False, format='R8G8B8A8_SRGB',
                    clamping='Repeat', filtration='Linear', reduction='Average')
        return {**info, **options}

    def test_texture_conversion_is_an_explicit_archive_setting(self):
        self.prepare()
        self.assertEqual(plistlib.loads((self.metadata / 'Player.plist').read_bytes())['TextureConversion'], 'none')
        with self.assertRaisesRegex(ValueError, 'strip-top-mip'):
            self.stage(True, strip_top_mip=True)
        for bad in (True, 1, 'dxt', 'ASTC', ''):
            with self.subTest(bad=bad), self.assertRaisesRegex(ValueError, 'TextureConversion'):
                self.patch_profile(TextureConversion=bad)
                self.prepare()
        self.patch_profile(TextureConversion='astc4x4', Assets='folders')
        with self.assertRaisesRegex(ValueError, 'archive'):
            self.prepare()
        build_ios.prepare(self.manifest, None, None, self.metadata, texture_conversion='none')
        self.assertEqual(plistlib.loads((self.metadata / 'Player.plist').read_bytes())['TextureConversion'], 'none')

    def test_cooked_mips_preserve_color_format_and_follow_content_changes(self):
        path = self.content / 'Тест.png'
        path.write_bytes(self.image(250))
        uid = '3550C57C-1111-4666-B4D3-84E7A00F9117'
        info = self.texture(path.name, uid)
        asset = self.content / (path.name + '.asset')
        asset.write_text(json.dumps(info))
        game = self.stage(True)
        original_id = json.loads((game / 'GamePackage.json').read_bytes())['packageId']
        self.assertFalse((game / 'TextureMips.bundle').exists())

        def read_texture(srgb):
            self.stage(True)
            self.assertFalse((game / 'TextureMips').exists())
            with zipfile.ZipFile(game / 'Content.bundle') as content:
                self.assertNotIn(path.name, content.namelist())
                self.assertNotIn(asset.name, content.namelist())
                self.assertNotIn(uid, json.loads(content.read('assets.yaml'))['assets'])
            with zipfile.ZipFile(game / 'TextureMips.bundle') as bundle:
                record = json.loads(bundle.read('assets.yaml'))['assets'][uid]
                self.assertEqual(record['alias'], path.name)
                self.assertEqual(record['sourceHash'], hashlib.sha256(path.read_bytes()).hexdigest())
                self.assertEqual(record['metadata']['format'], 'ASTC_4x4_' + ('SRGB' if srgb else 'UNORM') + '_BLOCK')
                self.assertEqual(record['metadata']['glbTextureIndex'], -1)
                self.assertEqual(bundle.getinfo(record['path']).compress_type, zipfile.ZIP_STORED)
                data = bundle.read(record['path'])
            tmp = self.root / 'image.ktx2'
            tmp.write_bytes(data)
            self.assertEqual(TextureCook.check_layout(tmp, srgb), len(data))
            return data

        self.patch_profile(TextureConversion='astc4x4', TextureBudgetMiB=0)
        first = read_texture(True)
        self.assertNotEqual(original_id, json.loads((game / 'GamePackage.json').read_bytes())['packageId'])
        self.assertEqual(struct.unpack_from('<II', first, 20), (9, 5))
        self.assertEqual(struct.unpack_from('<I', first, 40)[0], 4)
        before = (game / 'TextureMips.bundle').stat().st_mtime_ns
        self.patch_profile(TextureBudgetMiB=128)
        self.assertEqual(read_texture(True), first)
        self.assertEqual(before, (game / 'TextureMips.bundle').stat().st_mtime_ns)
        self.scene.write_text("name: Unrelated change\nprefabs: []\n")
        self.assertEqual(read_texture(True), first)
        info['format'] = 'R8G8B8A8_UNORM'
        asset.write_text(json.dumps(info))
        previous = read_texture(False)
        path.write_bytes(self.image(15))
        self.assertNotEqual(read_texture(False), previous)
        info['bShouldKeepCpuBuffers'] = True
        asset.write_text(json.dumps(info))
        self.stage(True)
        with zipfile.ZipFile(game / 'TextureMips.bundle') as textures:
            self.assertEqual(json.loads(textures.read('assets.yaml'))['assets'], {})
        with zipfile.ZipFile(game / 'Content.bundle') as content:
            self.assertEqual(content.read(path.name), self.image(15))
        self.assertEqual(path.read_bytes(), self.image(15))
        self.patch_profile(TextureConversion='none')
        self.stage(True)
        self.assertFalse((game / 'TextureMips.bundle').exists())
        self.assertEqual(len(json.loads((game / 'GamePackage.json').read_bytes())['archives']), 2)
        self.stage(False)
        self.assertFalse((game / 'TextureMips.bundle').exists())

    def test_trial_mip_strip_reindexes_existing_blocks_without_changing_authoring_or_cache(self):
        self.patch_profile(TextureConversion='astc4x4')
        profile = self.profile.read_bytes()
        for index, (name, width, height) in enumerate([('Odd.png', 9, 5), ('Point.png', 1, 1)]):
            uid = f'3550C57C-1111-4666-B4D3-84E7A00F911{index}'
            (self.content / name).write_bytes(self.image(112, width, height))
            (self.content / (name + '.asset')).write_text(json.dumps(self.texture(name, uid)))

        def package(strip):
            game = self.stage(True, strip_top_mip=strip)
            with zipfile.ZipFile(game / 'TextureMips.bundle') as bundle:
                assets = json.loads(bundle.read('assets.yaml'))['assets']
                images = {v['alias']: bundle.read(v['path']) for v in assets.values()}
            return json.loads((game / 'GamePackage.json').read_bytes())['packageId'], images

        def levels(data):
            count, = struct.unpack_from('<I', data, 40)
            return [data[start:start+size] for start, size, _ in struct.iter_unpack('<3Q', data[80:80+24*count])]

        full_id, full = package(False)
        trial_id, trial = package(True)
        self.assertNotEqual(full_id, trial_id)
        self.assertEqual(struct.unpack_from('<2I', trial['Odd.png'], 20), (4, 2))
        self.assertEqual(levels(trial['Odd.png']), levels(full['Odd.png'])[1:])
        self.assertEqual(trial['Point.png'], full['Point.png'])
        self.assertEqual(package(False), (full_id, full))
        self.assertEqual(self.profile.read_bytes(), profile)
        self.assertEqual((self.content / 'Odd.png').read_bytes(), self.image(112))

    def test_package_validation_rejects_a_damaged_texture_even_with_a_valid_zip(self):
        self.patch_profile(TextureConversion='astc4x4')
        (self.content / 'Road.png').write_bytes(self.image(220))
        game = self.stage(True)
        archive = game / 'TextureMips.bundle'
        broken = self.root / 'damaged'
        with zipfile.ZipFile(archive) as bundle:
            bundle.extractall(broken, [n for n in bundle.namelist() if n != '.sailor-files.json'])
        payload = next(broken.glob('*.ktx2'))
        payload.write_bytes(payload.read_bytes()[:-16])
        archive.unlink()
        subprocess.run([ENGINE, '--pack-assets', broken, archive, 'stored'], check=True, cwd=self.root, timeout=25)
        validation = subprocess.run([ENGINE, '--noconsole', '--validate-asset-catalog', '--workspace', game],
                                    cwd=self.root, env=dict(os.environ, HOME=str(self.root)), timeout=25,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        self.assertNotEqual(validation.returncode, 0, validation.stdout)
        self.assertIn('Invalid packaged texture', validation.stdout)

    def test_sharing_storage_keeps_both_samplers_and_engine_paths(self):
        self.patch_profile(TextureConversion='astc4x4')
        a, b, c = ('3550C57C-1111-4666-B4D3-84E7A00F911' + str(i) for i in range(3))
        for uid, source, name, clamping, fmt in (
                (a, self.project / 'SDK/Content', 'Engine.png', 'Repeat', 'R8G8B8A8_SRGB'),
                (b, self.content, 'Game.png', 'Clamp', 'R8G8B8A8_SRGB'),
                (c, self.content, 'Linear.png', 'Repeat', 'R8G8B8A8_UNORM')):
            (source / name).write_bytes(self.image(123))
            (source / (name + '.asset')).write_text(json.dumps(self.texture(name, uid, clamping=clamping, format=fmt)))
        game = self.stage(True)
        with zipfile.ZipFile(game / 'TextureMips.bundle') as bundle:
            entries = json.loads(bundle.read('assets.yaml'))['assets']
            self.assertEqual(len([n for n in bundle.namelist() if n.endswith('.ktx2')]), 2)
            self.assertEqual(entries[a]['path'], entries[b]['path'])
            self.assertNotEqual(entries[a]['path'], entries[c]['path'])
            self.assertEqual([entries[k]['alias'] for k in (a, b)], ['Engine.png', 'Game.png'])
            self.assertEqual([entries[k]['metadata']['clamping'] for k in (a, b)], ['Repeat', 'Clamp'])
        with zipfile.ZipFile(game / 'EngineContent.bundle') as engine:
            self.assertNotIn('Engine.png', engine.namelist())

    def test_external_image_uris_survive_cooking_for_json_and_binary_gltf(self):
        root = self.root / 'staged'
        content = root / 'Content'
        models = content / 'Models'
        models.mkdir(parents=True)
        (root / 'Engine/Content').mkdir(parents=True)
        (root / 'Engine/Content/assets.yaml').write_text('version: 1\nassets: {}')
        assets = {}
        for index, suffix in enumerate(('gltf', 'glb')):
            uid = '3F3C8935-313A-413E-A729-7919E8D9430' + str(index)
            model_id = '0ED32EEA-B019-4FE7-9DFB-61FAE4BF289' + str(index)
            name = f'Image {index}.png'
            (content / name).write_bytes(self.image(53 + index))
            assets[uid] = dict(path=name, metadata=self.texture(name, uid))
            model = models / f'Character.{suffix}'
            header = json.dumps(dict(asset={'version': '2.0'}, textures=[dict(source=0)],
                                     images=[dict(uri=f'../Image%20{index}.png')])).encode()
            if suffix == 'glb':
                # A GLB may contain only JSON when all payloads are external.
                header += b' ' * (-len(header) % 4)
                header = struct.pack('<4s4I', b'glTF', 2, 20 + len(header), len(header), 0x4e4f534a) + header
            model.write_bytes(header)
            path = model.relative_to(content).as_posix()
            assets[model_id] = dict(path=path, metadata=dict(assetInfoType='Sailor::ModelAssetInfo'))
        (content / 'assets.yaml').write_text(json.dumps(dict(version=1, assets=assets)))
        self.cache.mkdir()
        TextureCook.cook(root, self.cache, TextureCook.configuration())
        for index in range(2):
            self.assertEqual((content / f'Image {index}.png').read_bytes(), self.image(53 + index))
        self.assertEqual(json.loads((content / 'assets.yaml').read_bytes())['assets'], assets)
        self.assertFalse(json.loads((root / 'Bundles/TextureMips/assets.yaml').read_bytes())['assets'])

    def test_embedded_images_preserve_interleaved_geometry_and_cpu_textures(self):
        raw, retained = self.image(53), self.image(78)
        chunks = [b'head', raw, b'positions...', retained, b'uv01']
        data = bytearray()
        views = []
        for chunk in chunks:
            views.append(dict(buffer=0, byteOffset=len(data), byteLength=len(chunk)))
            data += chunk + bytes(-len(chunk) % 4)
        model = dict(asset={'version': '2.0'}, buffers=[dict(byteLength=len(data))], bufferViews=views,
                     textures=[dict(source=i) for i in (1, 0, 1)],
                     images=[dict(bufferView=i, mimeType='image/png') for i in (3, 1)],
                     materials=[dict(normalTexture=dict(index=0), pbrMetallicRoughness=dict(baseColorTexture=dict(index=1)))],
                     accessors=[dict(bufferView=i) for i in (0, 2, 4)])
        header = json.dumps(model).encode()
        header += b' ' * (-len(header) % 4)
        glb = (struct.pack('<4s4I', b'glTF', 2, 28 + len(header) + len(data), len(header), 0x4e4f534a) +
               header + struct.pack('<II', len(data), 0x004e4942) + data)
        root = self.root / 'staged'
        content = root / 'Content'
        content.mkdir(parents=True)
        (root / 'Engine/Content').mkdir(parents=True)
        (root / 'Engine/Content/assets.yaml').write_text('version: 1\nassets: {}')
        path = content / 'Character.glb'
        path.write_bytes(glb)
        a, b, c = ids = ['3550C57C-1111-4666-B4D3-84E7A00F911' + str(i) for i in range(3)]
        assets = {}
        for index, uid in enumerate(ids):
            meta = self.texture(path.name, uid, glbTextureIndex=index, bShouldKeepCpuBuffers=index == 1)
            assets[uid] = dict(path=path.name, meta=uid+'.asset', metadata=meta)
            (content / (uid+'.asset')).write_text(json.dumps(meta))
        (content / 'assets.yaml').write_text(json.dumps(dict(version=1, assets=assets)))
        self.cache.mkdir()
        TextureCook.cook(root, self.cache, TextureCook.configuration())
        cooked = TextureCook.Glb(path.read_bytes())
        self.assertNotIn(raw, cooked.binary)
        self.assertEqual(cooked.image(cooked.image_index(0)), retained)
        for i, accessor in enumerate(cooked.model['accessors']):
            view = cooked.model['bufferViews'][accessor['bufferView']]
            offset = view['byteOffset']
            self.assertEqual(cooked.binary[offset:offset+view['byteLength']], chunks[2*i])
        self.assertEqual(cooked.model['materials'], [dict(pbrMetallicRoughness=dict(baseColorTexture=dict(index=0)))])
        catalog = json.loads((content / 'assets.yaml').read_bytes())['assets']
        self.assertEqual(set(catalog), {b})
        self.assertEqual(catalog[b]['metadata']['glbTextureIndex'], 0)
        self.assertEqual(json.loads((content / (b+'.asset')).read_bytes()), catalog[b]['metadata'])
        textures = json.loads((root / 'Bundles/TextureMips/assets.yaml').read_bytes())['assets']
        self.assertEqual(set(textures), {a, c})
        self.assertEqual(textures[a]['path'], textures[c]['path'])
        self.assertNotIn('alias', textures[a])

    def test_vertex_colors_preserve_attribute_references_and_other_buffers(self):
        # Deliberately place colour data before geometry and animation samples.
        chunks = [struct.pack('<4f', 1., 1., 1., 1.), struct.pack('<3f', .25, .5, 0.),
                  struct.pack('<4f', 0., 1., .125, 77 / 255.), struct.pack('<3f', 1., 3., .1),
                  struct.pack('<3f', 3., -1., .25), struct.pack('<f', .5), b'\x00\x00\x00\x00']
        binary = b''.join(chunks)
        views, accessors = [], []
        for i, chunk in enumerate(chunks):
            views.append(dict(buffer=0, byteOffset=sum(map(len, chunks[:i])), byteLength=len(chunk)))
            accessors.append(dict(bufferView=i, count=1, componentType=5126 if i != 6 else 5125,
                                  type='SCALAR' if len(chunk) == 4 else 'VEC' + str(len(chunk)//4)))
        views[2]['byteStride'] = 16
        primitives = [dict(attributes=dict(POSITION=4, COLOR_0=i), indices=6) for i in (0, 1, 2, 3, 0)]
        model = dict(asset=dict(version='2.0'), buffers=[dict(byteLength=len(binary))], bufferViews=views,
                     accessors=accessors, meshes=[dict(primitives=primitives)],
                     animations=[dict(samplers=[dict(input=5, output=4)])])
        document = json.dumps(model).encode()
        document += b' ' * (-len(document) % 4)
        source = (struct.pack('<4sIII4s', b'glTF', 2, 28 + len(document) + len(binary), len(document), b'JSON') +
                  document + struct.pack('<I4s', len(binary), b'BIN\0') + binary)
        path = self.content / 'Colors.glb'
        path.write_bytes(source)
        profile = plistlib.loads(self.profile.read_bytes())
        self.profile.write_bytes(plistlib.dumps(dict(profile, PackVertexColors=True)))
        with self.assertRaisesRegex(ValueError, 'PackVertexColors'):
            self.stage(False)
        def payload():
            game = self.stage(True)
            with zipfile.ZipFile(game / 'Content.bundle') as archive:
                return archive.read(path.name)
        compact = TextureCook.Glb(payload())
        self.assertEqual(path.read_bytes(), source)
        self.assertEqual(compact.model['buffers'][0]['byteLength'], len(compact.binary))
        primitives = compact.model['meshes'][0]['primitives']
        for p in primitives:
            self.assertEqual((p['attributes']['POSITION'], p['indices']), (3, 5))
        for i in (0, 4):
            self.assertNotIn('COLOR_0', primitives[i]['attributes'])
        for i, expected in enumerate((bytes([64, 128, 0, 255]), bytes([0, 255, 32, 77]))):
            attr = compact.model['accessors'][primitives[i+1]['attributes']['COLOR_0']]
            self.assertEqual((attr['componentType'], attr['normalized'], attr['type']), (5121, True, 'VEC4'))
            self.assertEqual(compact.view_bytes(attr['bufferView']), expected)
        self.assertEqual(compact.model['bufferViews'][1]['byteStride'], 4)
        self.assertEqual(compact.model['animations'][0]['samplers'][0], dict(input=4, output=3))
        self.assertEqual([compact.view_bytes(i) for i in range(2, 6)], chunks[3:])
        self.assertEqual(VertexColors.pack(compact), (0, 0))
        self.profile.write_bytes(plistlib.dumps(profile))
        self.assertEqual(payload(), source)

    def test_rebuilding_switches_asset_layout_and_keeps_one_current_cache(self):
        (self.content / ".DS_Store").write_text("excluded")
        game = self.stage(False)
        self.assertTrue((game / "Content" / self.scene.name).exists())
        self.assertFalse((game / "Content/.DS_Store").exists())
        self.stage(True)
        self.assertFalse((game / "Content").exists())
        self.assertFalse((game / "Engine").exists())
        source = game / "Content.bundle"
        self.assertTrue((game / "EngineContent.bundle").exists())
        self.assertFalse((self.content / "assets.yaml").exists())
        with zipfile.ZipFile(source) as archive:
            self.assertIn("assets.yaml", archive.namelist())
            self.assertEqual(archive.read(self.scene.name), self.scene.read_bytes())
            self.assertNotIn(".DS_Store", archive.namelist())
        original = (game / "GamePackage.json").read_bytes()
        cooked = list(self.cache.glob("*/Content.bundle"))
        self.assertEqual(len(cooked), 1)
        before = cooked[0].stat().st_mtime_ns
        self.stage(True)
        self.assertEqual(cooked[0].stat().st_mtime_ns, before)
        self.assertEqual((game / "GamePackage.json").read_bytes(), original)
        self.scene.write_text("name: New scene\nprefabs: []\n")
        self.stage(True)
        self.assertNotEqual((game / "GamePackage.json").read_bytes(), original)
        self.assertEqual(list(self.cache.glob("*/Content.bundle")), cooked)
        with zipfile.ZipFile(source) as archive:
            self.assertEqual(archive.read(self.scene.name), self.scene.read_bytes())
        self.stage(False)
        self.assertFalse(source.exists())
        self.assertFalse((game / "GamePackage.json").exists())
        self.assertEqual((game / "Content" / self.scene.name).read_bytes(), self.scene.read_bytes())


if __name__ == "__main__":
    unittest.main()
