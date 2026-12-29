#!/usr/bin/env python3
"""Stage Sailor content into the iOS application before Xcode signs it."""
from __future__ import annotations

import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from Exec.iOS import GlbTextures, TextureCook, VertexColors
from build_ios import CONTENT_ARCHIVES, TEXTURE_ARCHIVE, package_archives


EXCLUDE = ('.DS_Store', '.DS_Store.asset', '._*')


def sync(source: Path, target: Path, *keep: str) -> None:
    target.mkdir(parents=True, exist_ok=True)
    # Only source asset trees need the authoring exclusions. Applying them to
    # the metadata pass would leave stale sidecars when switching to archives.
    filters = [f'--exclude={name}' for name in (keep or EXCLUDE)]
    if not keep:
        filters.append('--delete-excluded')
    subprocess.run(['/usr/bin/rsync', '-rtc' if keep else '-rt', '--delete', *filters,
                    str(source) + '/', str(target) + '/'], check=True)


def files(root: Path):
    def fail(error):
        raise error
    for folder, dirs, names in os.walk(root, onerror=fail):
        dirs.sort()
        for entry in dirs:
            path = Path(folder, entry)
            if path.is_symlink():
                raise ValueError(f'Cannot package a linked directory {path}')
        for entry in sorted(names):
            path = Path(folder, entry)
            if path.is_symlink() or not path.is_file():
                raise ValueError(f'Bundle assets must be regular files, found {path}')
            if entry in EXCLUDE or entry.startswith('._'):
                continue
            yield path


def fingerprint(sources, manifest, tool, archives, texture_config, strip_top_mip, pack_colors):
    # The package ID also selects Sailor's on-device cache. Keep it stable for
    # code-only changes and invalidate it for revised content or packer builds.
    digest = hashlib.sha256(manifest.read_bytes())
    digest.update(json.dumps([archives, texture_config, strip_top_mip, pack_colors]).encode())
    digest.update(Path(__file__).read_bytes())
    if texture_config:
        digest.update(Path(TextureCook.__file__).read_bytes())
    if texture_config or pack_colors:
        digest.update(Path(GlbTextures.__file__).read_bytes())
    if pack_colors:
        digest.update(Path(VertexColors.__file__).read_bytes())
    for root in (*sources, tool):
        digest.update(os.fsencode(root))
        for path in files(root) if root.is_dir() else (root,):
            stat = path.stat()
            digest.update(os.fsencode(path.relative_to(root)))
            digest.update(f'\0{stat.st_size}:{stat.st_mtime_ns}\0'.encode())
    return digest.hexdigest()[:32]


def cook(metadata: Path, sources, tool: Path, cache: Path, archives: tuple, strip_top_mip: bool,
         pack_colors: bool) -> None:
    if not tool.is_file():
        raise ValueError(f'Missing macOS asset packer: {tool}')
    manifest = metadata / 'workspace.sailor'
    config = TextureCook.configuration() if TEXTURE_ARCHIVE in archives else None
    identity = fingerprint(sources, manifest, tool, archives, config, strip_top_mip, pack_colors)
    marker = cache / 'GamePackage.json'
    if (marker.is_file() and json.loads(marker.read_bytes()).get('packageId') == identity and
            all((cache / name).is_file() and (cache / name).stat().st_size for _, name in archives)):
        return
    with tempfile.TemporaryDirectory(dir=cache) as temp:
        scratch = Path(temp)
        staged = scratch / 'Workspace'
        package = scratch / 'Package'
        package.mkdir()
        # Resolve sidecars on a disposable copy, never on the author's assets.
        for source, (folder, _) in zip(sources, CONTENT_ARCHIVES):
            target = staged / folder
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copytree(source, target, ignore=shutil.ignore_patterns(*EXCLUDE))
        shutil.copy2(manifest, staged / manifest.name)
        shutil.copy2(manifest, package / manifest.name)

        def invoke(*args):
            subprocess.run([tool, *args], check=True, cwd=scratch, env=dict(os.environ, HOME=str(scratch)))

        invoke('--noconsole', '--prepare-game-assets', '--write-asset-catalog', '--workspace', staged)
        if config:
            TextureCook.cook(staged, cache, config, strip_top_mip)
        if pack_colors:
            VertexColors.cook(path for folder, _ in CONTENT_ARCHIVES for path in files(staged / folder))
        for folder, name in archives:
            # KTX2 stores small mips first. Keep each entry seekable without Deflate.
            mode = 'stored' if name == TEXTURE_ARCHIVE[1] else 'fastest'
            invoke('--pack-assets', staged / folder, package / name, mode)
        document = dict(packageVersion=1, packageId=identity, initialCache=None,
                        archives=[dict(root=folder, file=name) for folder, name in archives])
        (package / 'GamePackage.json').write_text(json.dumps(document), encoding='utf-8')
        invoke('--noconsole', '--validate-asset-catalog', '--workspace', package)
        # Keep only the latest validated set per workspace. Publishing the
        # marker last makes a partial replacement a cache miss on the next run.
        marker.unlink(missing_ok=True)
        for _, name in archives:
            (package / name).replace(cache / name)
        if TEXTURE_ARCHIVE not in archives:
            (cache / TEXTURE_ARCHIVE[1]).unlink(missing_ok=True)
        (package / marker.name).replace(marker)


def install_files(cache: Path, destination: Path, names) -> None:
    destination.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=destination) as temp:
        for name in names:
            source, target = cache / name, destination / name
            if target.is_file() and not target.is_symlink():
                # Re-encoding a texture usually preserves its size. rsync -t can
                # miss two different revisions produced within the same second.
                before, after = source.stat(), target.stat()
                if before.st_size == after.st_size and before.st_mtime_ns == after.st_mtime_ns:
                    continue
            # Clone on APFS. Sharing mutable files via hard links could let
            # a signed application bundle change when rebuilding the cache.
            copy = Path(temp) / name
            if sys.platform != 'darwin' or subprocess.run(['/bin/cp', '-cp', source, copy]).returncode:
                shutil.copy2(source, copy)
            copy.replace(target)


def install_archive(metadata: Path, sources, tool: Path, cache: Path, game: Path) -> None:
    workspace = cache / hashlib.sha256(os.fsencode(sources[1].resolve())).hexdigest()[:32]
    workspace.mkdir(parents=True, exist_ok=True)
    # Device and simulator builds may share the same cooked data concurrently.
    with (workspace / '.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        player = plistlib.loads((metadata / 'Player.plist').read_bytes())
        archives = package_archives(player['TextureConversion'])
        cook(metadata, sources, tool, workspace, archives, player['StripTopMip'], player['PackVertexColors'])
        names = [name for _, name in archives] + ['GamePackage.json']
        sync(metadata, game, *('/' + name for name in names))
        install_files(workspace, game, names)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--app', type=Path)
    parser.add_argument('--metadata', type=Path, required=True)
    parser.add_argument('--engine', type=Path, required=True)
    parser.add_argument('--content', type=Path, required=True)
    parser.add_argument('--tool', type=Path)
    parser.add_argument('--cache', type=Path)
    args = parser.parse_args()
    # Use the actual device destination here. CMake's Xcode generator can
    # escape EFFECTIVE_PLATFORM_NAME inside generator-expression paths.
    app = args.app or Path(os.environ['TARGET_BUILD_DIR']) / os.environ['WRAPPER_NAME']
    if app.suffix != '.app' or not app.is_dir() or (app / 'Game').is_symlink():
        raise ValueError(f'Invalid iOS application destination: {app}')
    game = app / 'Game'
    sources = (args.engine, args.content)
    if args.tool:
        if not args.cache:
            parser.error('--tool requires --cache')
        install_archive(args.metadata, sources, args.tool, args.cache, game)
    else:
        sync(args.metadata, game, '/Engine/', '/Content/')
        for source, (folder, _) in zip(sources, CONTENT_ARCHIVES):
            if (game / folder).resolve() != game.resolve() / folder:
                raise ValueError(f'Invalid asset destination: {game / folder}')
            sync(source, game / folder)


if __name__ == '__main__':
    main()
