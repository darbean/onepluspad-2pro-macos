#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the read-only AIR shader seed cache shipped in NativeAdrenoMetal.bundle.

The cache is compiled offline against the NativeMetal A830 compiler and every
macOS metallib in the pinned OS image except Apple's AGX driver libraries
(AGXMetal*) and the iOS compatibility tree (System/iOSSupport).
"""
from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import platform
import runpy
import shutil
import subprocess
import sys
import tempfile
import time
import tomllib

REPO = Path(__file__).resolve().parents[2]
AIR_DIR = REPO / 'userland/nativemetal/cpp/air-to-nir'
CACHE_NAME = 'air-cache.nmpack'
TIMEOUT_SECONDS = 120
# Desktop/compositor priority: 3D, games, ML, vision and maps frameworks are out of scope.
EXCLUDED_PREFIXES = (
    '/System/Library/Frameworks/MLCompute.framework/',
    '/System/Library/Frameworks/SceneKit.framework/',
    '/System/Library/Frameworks/SpriteKit.framework/',
    '/System/Library/Frameworks/Vision.framework/',
    '/System/Library/PrivateFrameworks/AdaptiveMesh.framework/',
    '/System/Library/PrivateFrameworks/ClothPhysics.framework/',
    '/System/Library/PrivateFrameworks/CoreOCModules.framework/',
    '/System/Library/PrivateFrameworks/CoreRE.framework/',
    '/System/Library/PrivateFrameworks/CoreRE3DGSFoundation.framework/',
    '/System/Library/PrivateFrameworks/CoreUSDEdit.framework/',
    '/System/Library/PrivateFrameworks/Espresso.framework/',
    '/System/Library/PrivateFrameworks/GESS.framework/',
    '/System/Library/PrivateFrameworks/MXI.framework/',
    '/System/Library/PrivateFrameworks/Morpheus.framework/',
    '/System/Library/PrivateFrameworks/RealityCoreTextureImport.framework/',
    '/System/Library/PrivateFrameworks/VFX.framework/',
    '/System/Library/PrivateFrameworks/VFXAssets.framework/',
    '/System/Library/PrivateFrameworks/VectorKit.framework/',
    '/System/Library/PrivateFrameworks/VisionCore.framework/',
    '/System/Library/PrivateFrameworks/Vista.framework/',
    '/System/Library/SubFrameworks/RealityCoreDeformation.framework/',
    '/System/Library/SubFrameworks/RealityCoreRenderer.framework/',
    '/System/Library/SubFrameworks/RealityCoreTextureProcessing.framework/',
)


def file_digest(path: Path) -> str:
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def source_key(output: Path, dmg: Path | None, libraries: dict | None) -> str:
    state = hashlib.sha256()
    for path in sorted(AIR_DIR.rglob('*')):
        if path.is_file():
            state.update(path.relative_to(REPO).as_posix().encode() + b'\0')
            state.update(path.read_bytes() + b'\0')
    for rel in ('pins/native-metal.lock.toml', 'tools/native-metal/ir3-spill-oom.patch',
                'tools/build-support/air-cache.py'):
        path = REPO / rel
        state.update(rel.encode() + b'\0' + path.read_bytes() + b'\0')
    if dmg is not None:
        state.update(b'dmg\0' + file_digest(dmg).encode())
    else:
        state.update(b'metallibs\0')
        for digest, (_, rel) in sorted(libraries.items()):
            state.update(digest.encode() + rel.encode() + b'\0')
    worker = output / 'native-metal/NativeAdrenoMetal'
    if worker.is_file():
        state.update(file_digest(worker).encode())
    return state.hexdigest()


def system_dmg(inputs: Path, output: Path) -> Path:
    pins = REPO / 'pins'
    build = tomllib.loads((pins / 'kernel-build.lock.toml').read_text())['desktop_collection']['build']
    lock = tomllib.loads((pins / 'apple.lock.toml').read_text())
    member = next(m for m in lock['member'] if m['source'] == build and m.get('component') == 'OS')
    name = member.get('plain', member['file'])
    local = inputs / 'apple' / build / name
    if local.is_file():
        return local
    # The desktop step normally fetches the OS image later; fetch it here first so a
    # fresh clone can still compile the AIR cache on its first build.
    cache_root = output / 'desktop' / 'volumes' / 'apple'
    work = cache_root / build
    work.mkdir(parents=True, exist_ok=True)
    cached = work / name
    if not cached.is_file():
        if member.get('plain'):
            volumes = runpy.run_path(str(REPO / 'tools/build-support/volumes.py'))
            volumes['stage_encrypted'](inputs / 'apple' / build, work, member)
        fetch_lock = output / 'desktop' / 'volumes' / 'apple.lock.toml'
        if not fetch_lock.is_file():
            shutil.copyfile(pins / 'apple.lock.toml', fetch_lock)
        subprocess.run([sys.executable, REPO / 'tools/fetch-inputs.py', 'fetch', '--lock', str(fetch_lock),
                        '--cache', str(cache_root), '--source', build, '--only', member['file']], check=True)
    if not cached.is_file():
        raise SystemExit(f'AIR cache: missing pinned system image {cached}')
    return cached


def build_worker(mesa_src: Path, mesa_build: Path, out_bin: Path) -> None:
    if sys.platform != 'darwin' or platform.machine() != 'arm64':
        raise SystemExit('AIR cache: host precompile worker needs an arm64 macOS host')
    cxx = 'clang++'
    mesa_libs = [
        mesa_build / 'src/freedreno/ir3/libfreedreno_ir3.a',
        mesa_build / 'src/freedreno/isa/libir3encode.a',
        mesa_build / 'src/freedreno/isa/libir3decode.a',
        mesa_build / 'src/freedreno/common/libfreedreno_common.a',
        mesa_build / 'src/compiler/nir/libnir.a',
        mesa_build / 'src/compiler/isaspec/libisaspec.a',
        mesa_build / 'src/compiler/libcompiler.a',
        mesa_build / 'src/util/libmesa_util.a',
        mesa_build / 'src/c11/impl/libmesa_util_c11.a',
        mesa_build / 'src/util/libmesa_util_simd.a',
        mesa_build / 'src/util/blake3/libblake3.a',
    ]
    missing = [str(p) for p in mesa_libs if not p.is_file()]
    if missing:
        raise SystemExit('AIR cache: missing NativeMetal Mesa archives: ' + ', '.join(missing[:4]))
    cmd = [
        cxx, '-target', 'arm64e-apple-macos14.0', '-std=c++20', '-O2', '-DNDEBUG',
        '-Wall', '-Wextra', '-Werror',
        '-DHAVE_FUNC_ATTRIBUTE_PACKED=1', '-DNM_AIR_HAS_MESA=1',
        '-DUTIL_ARCH_LITTLE_ENDIAN=1', '-DUTIL_ARCH_BIG_ENDIAN=0',
        '-DHAVE_PTHREAD=1', '-DHAVE_TIMESPEC_GET=1', '-DHAVE_STRUCT_TIMESPEC=1',
        '-I', str(AIR_DIR / 'include'), '-I', str(AIR_DIR / 'src'),
        '-isystem', str(mesa_src / 'include'), '-isystem', str(mesa_src / 'src'),
        '-isystem', str(mesa_src / 'src/compiler'), '-isystem', str(mesa_src / 'src/compiler/nir'),
        '-isystem', str(mesa_src / 'src/freedreno'), '-isystem', str(mesa_src / 'src/freedreno/common'),
        '-isystem', str(mesa_src / 'src/freedreno/ir3'),
        '-isystem', str(mesa_build / 'src'), '-isystem', str(mesa_build / 'src/compiler'),
        '-isystem', str(mesa_build / 'src/compiler/nir'),
        '-isystem', str(mesa_build / 'src/freedreno/ir3'),
        '-isystem', str(mesa_build / 'src/freedreno/isa'),
        str(AIR_DIR / 'src/mtlb_parser.cpp'),
        str(AIR_DIR / 'src/bitcode_reader.cpp'),
        str(AIR_DIR / 'src/air_metadata.cpp'),
        str(AIR_DIR / 'src/air_to_nir.cpp'),
        str(AIR_DIR / 'src/ir3_pipeline.cpp'),
        str(AIR_DIR / 'src/air_to_nir_cabi.cpp'),
        str(AIR_DIR / 'src/air_cache.cpp'),
        str(AIR_DIR / 'tools/nm_air_precompile.cpp'),
        *map(str, mesa_libs),
        '-lpthread', '-lm', '-lz',
        '-o', str(out_bin),
    ]
    subprocess.run(cmd, check=True)


def metallibs(root: Path):
    found = {}
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames.sort()
        if dirpath == str(root / 'System'):
            dirnames[:] = [d for d in dirnames if d != 'iOSSupport']
        for name in sorted(filenames):
            if not name.endswith('.metallib'):
                continue
            path = Path(dirpath) / name
            rel = '/' + path.relative_to(root).as_posix()
            if rel.startswith('/System/Library/Extensions/AGXMetal'):
                continue
            if rel.startswith(EXCLUDED_PREFIXES):
                continue
            if not path.is_file():
                continue
            digest = file_digest(path)
            found.setdefault(digest, (path, rel))
    return found


def compile_one(worker: Path, cache_dir: Path, item):
    path, rel = item
    started = time.time()
    try:
        proc = subprocess.run([str(worker), str(path), '--chip', 'a830', '--fs-desc-set-1',
                               '--cache-dir', str(cache_dir)],
                              capture_output=True, text=True, errors='replace', timeout=TIMEOUT_SECONDS)
    except subprocess.TimeoutExpired:
        return {'path': rel, 'timeout': True, 'sec': round(time.time() - started, 1)}
    lines = [line for line in proc.stdout.strip().splitlines() if line.strip().startswith('{')]
    result = {'path': rel, 'sec': round(time.time() - started, 1), 'rc': proc.returncode}
    if proc.returncode != 0:
        result['stderr'] = proc.stderr[-300:]
    elif not lines:
        result['exception'] = proc.stdout[:200]
    else:
        result.update(json.loads(lines[-1]))
    return result


def reusable(pack: Path, stamp: Path, key: str) -> bool:
    if not stamp.is_file() or not pack.is_file() or not pack.stat().st_size:
        return False
    fields = stamp.read_bytes().splitlines()
    return len(fields) == 2 and fields[0] == key.encode() and fields[1] == file_digest(pack).encode()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--inputs', type=Path, required=True)
    parser.add_argument('--jobs', type=int, default=os.cpu_count() or 4)
    parser.add_argument('--metallib-root', type=Path, help='Already-mounted OS root (development/testing)')
    args = parser.parse_args()

    output = args.output.resolve()
    directory = output / 'air-cache'
    directory.mkdir(parents=True, exist_ok=True)
    pack = directory / CACHE_NAME
    stamp = directory / 'inputs.sha256'
    dmg = None if args.metallib_root else system_dmg(args.inputs, output)
    libraries = metallibs(args.metallib_root) if args.metallib_root else None
    key = source_key(output, dmg, libraries)
    if reusable(pack, stamp, key):
        print(f'AIR cache: reusing {pack} ({pack.stat().st_size / 1048576:.2f} MiB)')
        return 0

    stamp.unlink(missing_ok=True)
    mesa_src = output / 'native-metal/mesa'
    mesa_build = output / 'native-metal/mesa-build'
    worker = directory / 'nm_air_precompile'
    build_worker(mesa_src, mesa_build, worker)

    mount_ctx = None
    if args.metallib_root is not None:
        root = args.metallib_root
    else:
        mount_ctx = tempfile.TemporaryDirectory(dir=directory, prefix='mount-')
        root = Path(mount_ctx.name)
        subprocess.run(['hdiutil', 'attach', '-readonly', '-nobrowse', '-noverify', '-mountpoint', str(root), str(dmg)],
                       check=True, stdout=subprocess.DEVNULL)
    try:
        items = list((libraries if libraries is not None else metallibs(root)).values())
        print(f'AIR cache: compiling {len(items)} unique metallibs from {root}', flush=True)
        started = time.time()
        with tempfile.TemporaryDirectory(dir=directory, prefix='tree-') as tree:
            cache_dir = Path(tree)
            results = []
            with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, min(args.jobs, 16))) as pool:
                for result in pool.map(lambda item: compile_one(worker, cache_dir, item), items):
                    results.append(result)
            elapsed = time.time() - started
            report = {
                'elapsed_sec': round(elapsed, 1),
                'unique_blobs': len(items),
                'entries': sum(r.get('entries', 0) for r in results),
                'pass': sum(r.get('pass', 0) for r in results),
                'pass_fc0': sum(r.get('pass_fc0', 0) for r in results),
                'pass_synthetic_fc': sum(r.get('pass_synthetic_fc', 0) for r in results),
                'fail': sum(r.get('fail', 0) for r in results),
                'cache_stores': sum(r.get('cache_stores', 0) for r in results),
                'timeouts': [r['path'] for r in results if r.get('timeout')],
                'errors': [r for r in results if 'stderr' in r or 'exception' in r],
            }
            tmp_pack = cache_dir / CACHE_NAME
            count, size, sha = runpy.run_path(str(AIR_DIR / 'tools/pack_air_cache.py'))['pack_dir'](
                cache_dir, tmp_pack)
            os.replace(tmp_pack, pack)
            report.update({'pack_entries': count, 'pack_bytes': size, 'pack_sha256': sha,
                           'metallibs': len(items)})
            (directory / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    finally:
        if mount_ctx is not None:
            subprocess.run(['hdiutil', 'detach', '-force', str(root)], check=False,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            mount_ctx.cleanup()

    stamp.write_text(f'{key}\n{sha}\n')
    print(f'AIR cache: {count} shaders, {len(items)} metallibs, PASS={report["pass"]}, '
          f'skipped={len(report["timeouts"]) + len(report["errors"])}, '
          f'pack={size / 1048576:.2f} MiB sha256={sha}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
