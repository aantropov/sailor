#!/usr/bin/env python3
"""Build an arm64 Sailor game for an iPhone or the iOS Simulator from macOS."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

import update_deps

ROOT = Path(__file__).resolve().parent
CONTENT_ARCHIVES = (('Engine/Content', 'EngineContent.bundle'), ('Content', 'Content.bundle'))
TEXTURE_ARCHIVE = ('Bundles/TextureMips', 'TextureMips.bundle')
TEXTURE_CONVERSIONS = ('none', 'astc4x4')
# The static player reads its own files and measures intervals between frames.
PLAYER_REASONS = {
    'NSPrivacyAccessedAPICategoryFileTimestamp': 'C617.1',
    'NSPrivacyAccessedAPICategorySystemBootTime': '35F9.1',
}
VCPKG = ROOT / 'External/vcpkg'
MOLTENVK_VERSION = '1.4.2'
MOLTENVK_SHA256 = '562a15a29bc358446a56a4091c5f7e08f604184187c1d34f712148b61ef17276'
PORTS = (
    'draco', 'glm', 'imgui', 'imguizmo', 'joltphysics', 'magic-enum', 'meshoptimizer',
    'miniaudio', 'miniz', 'nlohmann-json', 'refl-cpp', 'spirv-reflect', 'stb', 'tbb',
    'tinygltf', 'yaml-cpp', 'shaderc', 'vulkan-headers',
)
# shaderc also statically links these target ports. The same vcpkg tree can
# contain unrelated or host-only tools, so don't ship the entire share directory.
NOTICE_PORTS = tuple(sorted((*PORTS, 'glslang', 'spirv-headers', 'spirv-tools')))


def run(*args, **kwargs):
    subprocess.run([str(arg) for arg in args], check=True, **kwargs)


def install_ports(triplet: str, jobs: int) -> None:
    if not (VCPKG / 'scripts/buildsystems/vcpkg.cmake').is_file():
        raise ValueError('Initialize the External/vcpkg submodule first.')
    exe = VCPKG / 'vcpkg'
    if not update_deps.has_current_vcpkg_tool(str(exe), update_deps.required_vcpkg_tool_release()):
        run('/bin/sh', VCPKG / 'bootstrap-vcpkg.sh', '-disableMetrics', cwd=VCPKG)
    run(exe, 'install', '--triplet', triplet, '--overlay-ports=' + update_deps.VCPKG_OVERLAY_PORTS,
        '--overlay-triplets=' + update_deps.VCPKG_OVERLAY_TRIPLETS, *PORTS, cwd=VCPKG,
        env=dict(os.environ, VCPKG_MAX_CONCURRENCY=str(jobs), VCPKG_DISABLE_METRICS='1'))


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            digest.update(block)
    return digest.hexdigest()


def moltenvk() -> Path:
    deps = ROOT / 'build/ios-deps'
    deps.mkdir(parents=True, exist_ok=True)
    archive = deps / f'MoltenVK-all-{MOLTENVK_VERSION}.tar'
    if not archive.exists() or sha256(archive) != MOLTENVK_SHA256:
        url = f'https://github.com/KhronosGroup/MoltenVK/releases/download/v{MOLTENVK_VERSION}/MoltenVK-all.tar'
        with tempfile.TemporaryDirectory(dir=deps) as folder:
            download = Path(folder) / 'download.tar'
            run('curl', '--fail', '--location', '--retry', '3', url, '--output', download)
            if sha256(download) != MOLTENVK_SHA256:
                raise ValueError('MoltenVK release checksum mismatch.')
            download.replace(archive)
    framework = Path('MoltenVK/MoltenVK/static/MoltenVK.xcframework')
    marker = deps / 'release.sha256'
    if (not marker.exists() or marker.read_text().strip() != MOLTENVK_SHA256 or
            not all((deps / framework / arch / 'libMoltenVK.a').is_file()
                    for arch in ('ios-arm64', 'ios-arm64_x86_64-simulator'))):
        run('tar', '-xf', archive, '-C', deps, framework, 'MoltenVK/LICENSE')
        marker.write_text(MOLTENVK_SHA256 + '\n')
    return deps / framework


def yaml_mapping(path: Path) -> dict:
    try:
        import yaml
    except ImportError:
        # Xcode's Python has no PyYAML. Use macOS Psych without installing host packages.
        reader = 'puts JSON.generate(YAML.safe_load(File.read(ARGV.fetch(0), encoding: "bom|utf-8")))'
        value = json.loads(subprocess.check_output(['/usr/bin/ruby', '-ryaml', '-rjson', '-e', reader, path]))
    else:
        value = yaml.safe_load(path.read_text(encoding='utf-8-sig'))
    if not isinstance(value, dict):
        raise ValueError(f'Expected a YAML mapping in {path}')
    return value


def within(root: Path, relative: str) -> Path:
    if not relative or Path(relative).is_absolute():
        raise ValueError(f'Expected a relative path under {root}')
    path = (root / relative).resolve()
    if path == root or root not in path.parents:
        raise ValueError(f'Path escapes {root}: {relative}')
    return path


def write_changed(path: Path, data: bytes) -> None:
    if not path.is_file() or path.read_bytes() != data:
        path.write_bytes(data)


def write_dependency_notices(share: Path, metadata: Path) -> None:
    sections = []
    for port in NOTICE_PORTS:
        source = share / port / 'copyright'
        notice = source.read_bytes()
        if not notice.strip():
            raise ValueError(f'Empty dependency notice: {source}')
        sections.append(f'--- {port} ---\n\n'.encode() + notice)
    write_changed(metadata / 'DependencyNotices.txt', b'\n\n'.join(sections))


def prepare_privacy(platform_dir: Path, output: Path) -> Path:
    """Merge the static engine's required reasons with the game's own declarations."""
    source = platform_dir / 'PrivacyInfo.xcprivacy'
    data = plistlib.loads(source.read_bytes()) if source.exists() else {}
    if not isinstance(data, dict) or not isinstance(data.get('NSPrivacyAccessedAPITypes', []), list):
        raise ValueError(f'Invalid privacy manifest: {source}')
    entries = data.setdefault('NSPrivacyAccessedAPITypes', [])
    categories = {}
    for entry in entries:
        name = entry.get('NSPrivacyAccessedAPIType') if isinstance(entry, dict) else None
        reasons = entry.get('NSPrivacyAccessedAPITypeReasons') if name else None
        if (not isinstance(name, str) or not name or name in categories or not isinstance(reasons, list)
                or not reasons or not all(isinstance(item, str) and item for item in reasons)):
            raise ValueError(f'Invalid or duplicate required reason category in {source}')
        categories[name] = reasons
    for name, reason in PLAYER_REASONS.items():
        if name not in categories:
            entries.append(dict(NSPrivacyAccessedAPIType=name, NSPrivacyAccessedAPITypeReasons=[reason]))
        elif reason not in categories[name]:
            categories[name].append(reason)
    output.mkdir(parents=True, exist_ok=True)
    target = output / source.name
    write_changed(target, plistlib.dumps(data))
    return target


def player_settings(project: dict, profile: dict) -> dict:
    if project.get('settingsVersion') != 1:
        raise ValueError('Expected settingsVersion 1.')
    graphics = project['graphics']
    presets = graphics['presets']
    quality = profile.get('DefaultQuality', graphics['defaultQuality'])
    if quality not in presets:
        raise ValueError(f'Unknown iOS quality preset {quality}')
    graphics['defaultQuality'] = quality
    if 'ShadowCascadeResolutions' in profile:
        sizes = profile['ShadowCascadeResolutions']
        if (not isinstance(sizes, list) or not 1 <= len(sizes) <= 5 or
                any(type(size) is not int or not 32 <= size <= 8192 or size & (size - 1) for size in sizes)):
            raise ValueError('ShadowCascadeResolutions requires 1 to 5 powers of two in [32, 8192].')
    if 'ShadowDistance' in profile:
        distance = profile['ShadowDistance']
        if type(distance) not in (int, float) or not 1 <= distance <= 10000:
            raise ValueError('ShadowDistance must be in [1, 10000] meters.')
    # Start from the same mobile budget for every tier when requested. Copy
    # before overriding any tier so the result is independent of preset order.
    if 'BaseQuality' in profile:
        base = profile['BaseQuality']
        if not isinstance(base, str) or base not in presets:
            raise ValueError(f'Unknown iOS BaseQuality {base}')
        presets = graphics['presets'] = {name: presets[base].copy() for name in presets}
    overrides = profile.get('QualityOverrides', {})
    if not isinstance(overrides, dict) or overrides.keys() - presets.keys():
        raise ValueError('QualityOverrides must map project preset names to overrides.')
    for name, preset in presets.items():
        override = overrides.get(name, {})
        if not isinstance(override, dict) or override.keys() - {'ResolutionFactor', 'LodOffset'}:
            raise ValueError(f'Invalid QualityOverrides for {name}.')
        if 'ShadowCascadeResolutions' in profile:
            preset['shadowCascadeCount'] = len(sizes)
            preset['shadowCascadeResolutions'] = sizes.copy()
        if 'ShadowDistance' in profile:
            preset['shadowDistance'] = float(distance)
        if 'ShadowCascadeResolutions' in profile or 'ShadowDistance' in profile:
            # The mobile cascade budget covers the near range only.
            preset['distantShadowDistance'] = 0.0
        if 'ResolutionFactor' in profile or 'ResolutionFactor' in override:
            factor = override.get('ResolutionFactor', profile.get('ResolutionFactor'))
            if type(factor) not in (int, float) or not 0.25 <= factor <= 2.0:
                raise ValueError('ResolutionFactor must be in [0.25, 2.0].')
            preset['resolutionFactor'] = float(factor)
        if 'LodOffset' in override:
            offset = override['LodOffset']
            bias = preset.get('lodBias')
            if type(offset) is not int or type(bias) is not int or not -8 <= bias + offset <= 8:
                raise ValueError(f'LodOffset for {name} must produce an integer lodBias in [-8, 8].')
            preset['lodBias'] = bias + offset
        if 'TextureBudgetMiB' in profile:
            budget = profile['TextureBudgetMiB']
            if type(budget) is not int or not 0 <= budget <= 65536:
                raise ValueError('TextureBudgetMiB must be in [0, 65536].')
            preset['textureStreamingBudgetMiB'] = budget
            preset['textureStreamingHysteresisMiB'] = min(preset.get('textureStreamingHysteresisMiB', 0), budget // 8)
        if 'FPSCap' in profile:
            cap = profile['FPSCap']
            if not isinstance(cap, int) or not 1 <= cap <= 1000:
                raise ValueError('FPSCap must be in [1, 1000].')
            preset['fpsCap'] = cap
    return project


def package_archives(conversion: str) -> tuple:
    if conversion not in TEXTURE_CONVERSIONS:
        raise ValueError('TextureConversion must be none or astc4x4.')
    return CONTENT_ARCHIVES + ((TEXTURE_ARCHIVE,) if conversion == 'astc4x4' else ())


def prepare(workspace: Path, world: str | None, bundle_id: str | None, metadata: Path,
            assets: str | None = None, asset_tool: Path | None = None, texture_conversion: str | None = None,
            strip_top_mip: bool = False) -> dict:
    workspace = workspace.resolve()
    root = workspace.parent
    manifest = yaml_mapping(workspace)
    if manifest.get('manifestVersion') != 1:
        raise ValueError('Expected a version 1 .sailor manifest.')
    content = within(root, manifest['contentPath'])
    engine_root = (root / manifest['enginePath']).resolve()
    engine_content = engine_root / 'Content'
    if not engine_content.is_dir():
        raise ValueError(f'Engine content not found at {engine_content}')
    source = ''
    if manifest.get('logicModuleName'):
        source = within(root, manifest['sourcePath'])
        if not source.is_dir():
            raise ValueError(f'Workspace logic sources not found at {source}')
    profile_path = root / 'Platforms/iOS/Player.plist'
    profile = {}
    if profile_path.exists():
        profile = plistlib.loads(profile_path.read_bytes())
        if profile.get('Version') != 1:
            raise ValueError('Expected Version 1 in Platforms/iOS/Player.plist.')
    conversion = profile.get('TextureConversion', 'none') if texture_conversion is None else texture_conversion
    package_archives(conversion)
    pack_colors = profile.get('PackVertexColors', False)
    if type(pack_colors) is not bool:
        raise ValueError('PackVertexColors must be a boolean.')
    assets = assets or profile.get('Assets', 'archive' if conversion != 'none' or pack_colors else 'folders')
    if assets not in ('folders', 'archive'):
        raise ValueError('Assets must be folders or archive.')
    if assets == 'folders' and conversion != 'none':
        raise ValueError('TextureConversion requires Assets=archive. Use --texture-conversion none for loose files.')
    if assets == 'folders' and pack_colors:
        raise ValueError('PackVertexColors requires Assets=archive.')
    if strip_top_mip and conversion == 'none':
        raise ValueError('--strip-top-mip requires ASTC texture conversion.')
    tool = ''
    if assets == 'archive':
        candidates = [asset_tool.resolve()] if asset_tool else [
            engine_root / 'bin/SailorEngine-Release', ROOT / 'Binaries/SailorEngine-Release']
        tool = next((path for path in candidates if path.is_file() and os.access(path, os.X_OK)), None)
        if tool is None:
            raise ValueError('Archive packaging requires --asset-tool pointing to a macOS SailorEngine-Release.')
    world = world or profile.get('World')
    if not world:
        raise ValueError('Pass --world relative to the workspace content directory.')
    scene = within(content, world)
    if not scene.is_file() or scene.suffix != '.world':
        raise ValueError(f'Startup world not found at {scene}')
    identifier = bundle_id or profile.get('BundleIdentifier') or 'org.sailorengine.player'
    if not re.fullmatch(r'[A-Za-z0-9-]+(?:\.[A-Za-z0-9-]+)+', identifier):
        raise ValueError(f'Invalid bundle identifier: {identifier}')
    marketing = profile.get('MarketingVersion', (ROOT / 'VERSION').read_text().strip())
    build_number = profile.get('BuildNumber', '1')
    if not isinstance(marketing, str) or not re.fullmatch(r'[0-9]+(?:\.[0-9]+){2}', marketing):
        raise ValueError('MarketingVersion must be a string with three numeric components.')
    if not isinstance(build_number, str) or not re.fullmatch(r'[0-9]+(?:\.[0-9]+){0,2}', build_number):
        raise ValueError('BuildNumber must be a string with one to three numeric components.')
    player = {
        'Version': 1,
        'World': scene.relative_to(content).as_posix(),
        'TextureConversion': conversion,
        'PackVertexColors': pack_colors,
        'StripTopMip': strip_top_mip,
        'Controls': profile.get('Controls', 'pointer'),
        'MaxDimension': profile.get('MaxDimension', 0),
        'Environment': profile.get('Environment', {}),
    }
    if player['Controls'] not in ('pointer', 'fps'):
        raise ValueError('Controls must be pointer or fps.')
    if 'Shortcuts' in profile:
        shortcuts = profile['Shortcuts']
        if player['Controls'] != 'fps' or not isinstance(shortcuts, list):
            raise ValueError('Shortcuts requires the fps controls and an array of Key and Label entries.')
        keys = set()
        for action in shortcuts:
            if (not isinstance(action, dict) or set(action) != {'Key', 'Label'} or
                    not isinstance(action['Key'], str) or not re.fullmatch('[0-9A-Z]', action['Key']) or
                    not isinstance(action['Label'], str) or not action['Label'].strip() or action['Key'] in keys):
                raise ValueError('Each shortcut must have a unique A-Z or 0-9 Key and a nonempty Label.')
            keys.add(action['Key'])
        player['Shortcuts'] = shortcuts
    if type(player['MaxDimension']) is not int or not 0 <= player['MaxDimension'] <= 16384:
        raise ValueError('MaxDimension must be in [0, 16384].')
    if not isinstance(player['Environment'], dict) or not all(
            re.fullmatch(r'[A-Za-z_][A-Za-z_0-9]*', k) and isinstance(v, str)
            for k, v in player['Environment'].items()):
        raise ValueError('Environment must map variable names to strings.')
    manifest.update(enginePath='Engine', engineReferenceKind='installed', contentPath='Content',
                    sourcePath='Source', generatedProjectPath='Generated', cachePath='Cache',
                    buildPath='Cache/Build', logicOutputPath='Binaries')
    metadata.mkdir(parents=True, exist_ok=True)
    write_changed(metadata / 'Player.plist', plistlib.dumps(player))
    # JSON is the flow form of YAML accepted by both Sailor readers.
    write_changed(metadata / 'workspace.sailor', json.dumps(manifest, ensure_ascii=False).encode())
    settings = root / 'ProjectSettings.yaml'
    output = metadata / 'ProjectSettings.yaml'
    if settings.exists():
        write_changed(output, json.dumps(player_settings(yaml_mapping(settings), profile), ensure_ascii=False).encode())
    elif output.exists():
        output.unlink()
    privacy = prepare_privacy(profile_path.parent, metadata.parent / 'PlayerResources')
    return dict(SOURCE=source, CONTENT=content, ENGINE_CONTENT=engine_content, RESOURCES=metadata, ASSET_TOOL=tool,
                PRIVACY=privacy, MARKETING_VERSION=marketing, BUILD_NUMBER=build_number,
                PLATFORM_DIR=profile_path.parent,
                BUNDLE_ID=identifier, NAME=profile.get('DisplayName', manifest['name']))


def build(args: argparse.Namespace) -> Path:
    if sys.platform != 'darwin' or platform.machine() != 'arm64':
        raise ValueError('The iOS build requires Apple Silicon macOS with Xcode.')
    if args.jobs < 1:
        raise ValueError('--jobs must be positive.')
    if args.export and os.path.lexists(args.export / 'SailorPlayer.app'):
        raise ValueError('The destination already contains SailorPlayer.app. Choose a new export directory.')
    # GUI-launched editors may not inherit Homebrew's PATH.
    os.environ['PATH'] = os.pathsep.join((os.environ.get('PATH', os.defpath), '/opt/homebrew/bin', '/usr/local/bin'))
    simulator = args.platform == 'simulator'
    triplet = 'arm64-sailor-ios' + ('-simulator' if simulator else '')
    sdk = 'iphonesimulator' if simulator else 'iphoneos'
    run('xcrun', '--sdk', sdk, '--show-sdk-path')
    default = ROOT / 'build' / ('ios-' + args.platform + ('-xcode' if args.xcode else ''))
    output = (args.build_dir or default).resolve()
    options = prepare(args.workspace, args.world, args.bundle_id, output / 'PlayerMetadata',
                      args.assets, args.asset_tool, args.texture_conversion, args.strip_top_mip)
    options['PACKAGE_CACHE'] = ROOT / 'build/ios-deps/Packages'
    if not args.skip_ports:
        install_ports(triplet, args.jobs)
    options['MOLTENVK'] = moltenvk()
    options['TEAM'] = args.team or ''
    source = options['MOLTENVK'].parents[2] / 'LICENSE'
    write_changed(options['RESOURCES'] / 'MoltenVK-License.txt', source.read_bytes())
    write_dependency_notices(VCPKG / 'installed' / triplet / 'share', options['RESOURCES'])
    licenses = options['ENGINE_CONTENT'].parent / 'ThirdPartyLicenses.txt'
    if not licenses.exists():
        licenses = ROOT / 'ThirdPartyLicenses.txt'
    if licenses.exists():
        write_changed(options['RESOURCES'] / 'ThirdPartyLicenses.txt', licenses.read_bytes())
    configure = [
        'cmake', '-S', ROOT, '-B', output, '-G', 'Xcode' if args.xcode else 'Ninja',
        '-DCMAKE_SYSTEM_NAME=iOS', f'-DCMAKE_OSX_SYSROOT={sdk}', '-DCMAKE_OSX_ARCHITECTURES=arm64',
        '-DCMAKE_OSX_DEPLOYMENT_TARGET=17.0', '-DSAILOR_BUILD_EXECUTABLE=ON',
        f'-DCMAKE_TOOLCHAIN_FILE={VCPKG}/scripts/buildsystems/vcpkg.cmake',
        f'-DVCPKG_TARGET_TRIPLET={triplet}',
    ]
    if args.xcode:
        configure.append(f'-DCMAKE_CONFIGURATION_TYPES={args.config}')
    else:
        configure.append(f'-DCMAKE_BUILD_TYPE={args.config}')
    run(*configure, *(f'-DSAILOR_IOS_{k}={v}' for k, v in options.items()))
    if args.xcode:
        project = output / 'Sailor.xcodeproj'
        if not args.export:
            return project
        run('xcodebuild', '-project', project, '-scheme', 'SailorPlayer', '-configuration', args.config,
            '-destination', 'generic/platform=iOS Simulator' if simulator else 'generic/platform=iOS',
            '-jobs', args.jobs, 'CODE_SIGNING_ALLOWED=NO', '-quiet', 'build')
        app = output / f'{args.config}-{sdk}' / 'SailorPlayer.app'
    else:
        run('cmake', '--build', output, '--target', 'SailorIOSBundle', '--parallel', args.jobs)
        app = output / 'SailorPlayer.app'
    run('/usr/bin/plutil', '-lint', app / 'Info.plist', app / 'Game/Player.plist')
    validate(app, options['BUNDLE_ID'], simulator)
    if simulator:
        run('/usr/bin/codesign', '--force', '--sign', '-', '--timestamp=none', app)
    if args.export:
        app = Path(shutil.copytree(app, args.export / app.name))
    return app


def validate(app: Path, identifier: str, simulator: bool) -> None:
    info = plistlib.loads((app / 'Info.plist').read_bytes())
    privacy = plistlib.loads((app / 'PrivacyInfo.xcprivacy').read_bytes())
    declared = {e['NSPrivacyAccessedAPIType']: e['NSPrivacyAccessedAPITypeReasons']
                for e in privacy.get('NSPrivacyAccessedAPITypes', [])}
    if any(reason not in declared.get(key, []) for key, reason in PLAYER_REASONS.items()):
        raise ValueError('Missing engine reasons in the app privacy manifest.')
    if info['CFBundleIdentifier'] != identifier or info['UIDeviceFamily'] != [1]:
        raise ValueError('The bundle identifier or device family differs from the iPhone configuration.')
    executable = within(app, info['CFBundleExecutable'])
    version = subprocess.check_output(['xcrun', 'vtool', '-show-build', executable], text=True)
    sdk = 'IOSSIMULATOR' if simulator else 'IOS'
    if not re.search(rf'platform\s+{sdk}\b', version):
        raise ValueError(f'Expected an {sdk} executable at {executable}.')
    game = app / 'Game'
    player = plistlib.loads((game / 'Player.plist').read_bytes())
    if not (game / 'workspace.sailor').is_file():
        raise ValueError('Missing workspace manifest in the app bundle.')
    validate_content(game, player)


def validate_content(game: Path, player: dict) -> None:
    expected = package_archives(player['TextureConversion'])
    package = game / 'GamePackage.json'
    if (game / 'TextureMips').exists() or (game / TEXTURE_ARCHIVE[1]).is_file() != (TEXTURE_ARCHIVE in expected):
        raise ValueError('Texture archives do not match TextureConversion.')
    if package.exists():
        document = json.loads(package.read_bytes())
        archives = document['archives']
        if document['packageVersion'] != 1 or archives != [dict(root=root, file=name) for root, name in expected]:
            raise ValueError('Unexpected archives in GamePackage.json.')
        for archive in archives:
            with zipfile.ZipFile(within(game, archive['file'])) as contents:
                names = contents.namelist()
                if 'assets.yaml' not in names or (archive['root'] == 'Content' and player['World'] not in names):
                    raise ValueError(f'Missing content or startup world in {archive["file"]}.')
                if archive['file'] == TEXTURE_ARCHIVE[1]:
                    catalog = json.loads(contents.read('assets.yaml'))['assets']
                    files = {record['path'] for record in catalog.values()}
                    if (files != {n for n in names if n.endswith('.ktx2')} or
                            any(contents.getinfo(n).compress_type != zipfile.ZIP_STORED for n in files)):
                        raise ValueError('Expected stored KTX2 entries for all converted textures.')
    elif (TEXTURE_ARCHIVE in expected or not within(game / 'Content', player['World']).is_file()
          or not (game / 'Engine/Content').is_dir()):
        raise ValueError('Missing startup world or engine content in app bundle.')


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--workspace', required=True, type=Path, help='Path to a .sailor manifest')
    parser.add_argument('--world', help='Startup .world relative to the workspace Content directory')
    parser.add_argument('--platform', choices=('device', 'simulator'), default='device')
    parser.add_argument('--config', choices=('Release', 'Debug'), default='Release')
    parser.add_argument('--assets', choices=('archive', 'folders'), help='Override the workspace packaging mode')
    parser.add_argument('--texture-conversion', choices=TEXTURE_CONVERSIONS, help='Override iOS texture conversion')
    parser.add_argument('--strip-top-mip', action='store_true',
                        help='Test a smaller iOS package by omitting mip zero from multi-level ASTC textures')
    parser.add_argument('--asset-tool', type=Path, help='Path to a native macOS SailorEngine-Release for archives')
    parser.add_argument('--bundle-id', help='Override the bundle identifier for signing in Xcode')
    parser.add_argument('--build-dir', type=Path, help='Dedicated CMake output directory')
    parser.add_argument('--xcode', action='store_true', help='Generate an Xcode project for signing and running')
    parser.add_argument('--export', type=Path, help='Build and copy the app into this directory without overwriting')
    parser.add_argument('--team', help='Apple development team ID for Xcode')
    parser.add_argument('--skip-ports', action='store_true', help='Use previously installed iOS vcpkg ports')
    parser.add_argument('--jobs', type=int, default=4, help='Maximum parallel jobs (default 4)')
    args = parser.parse_args()
    if args.team and not args.xcode:
        parser.error('--team requires --xcode. Ninja device builds are unsigned.')
    try:
        result = build(args)
    except (OSError, KeyError, ValueError, RuntimeError, zipfile.BadZipFile, subprocess.CalledProcessError) as error:
        print(f'iOS build failed: {error}', file=sys.stderr)
        return 1
    print(f'Sailor iOS output: {result}')
    if args.platform == 'device':
        if args.xcode:
            print('Select the SailorPlayer scheme and a signing team in Xcode to run on an iPhone.')
        else:
            print('Unsigned iPhone build. Generate with --xcode and choose a team to run on a device.')
    return 0


if __name__ == '__main__':
    sys.exit(main())
