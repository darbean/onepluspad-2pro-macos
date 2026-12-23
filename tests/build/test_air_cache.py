#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise AIR input and pack identity without compiling shaders."""
from pathlib import Path
import plistlib
import runpy
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
AIR = runpy.run_path(str(ROOT / 'tools/build-support/air-cache.py'))


class AirCacheTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.pack = self.root / 'air-cache.nmpack'
        self.pack.write_bytes(b'original')

    def test_same_size_replacement(self):
        for name in ('image.dmg', 'test.metallib'):
            path = self.root / name
            keys = []
            for data in (b'aa', b'bb'):
                path.write_bytes(data)
                dmg = path if name.endswith('.dmg') else None
                libs = None if dmg else AIR['metallibs'](self.root)
                keys.append(AIR['source_key'](self.root, dmg, libs))
            self.assertNotEqual(*keys)

    def test_stamp_binds_inputs_and_bytes(self):
        stamp = self.root / 'inputs.sha256'
        reuse = AIR['reusable']
        self.assertFalse(reuse(self.pack, stamp, 'key'))
        stamp.write_text('key\n')
        self.assertFalse(reuse(self.pack, stamp, 'key'))
        stamp.write_text('key\n' + AIR['file_digest'](self.pack) + '\n')
        self.assertTrue(reuse(self.pack, stamp, 'key'))
        self.assertFalse(reuse(self.pack, stamp, 'other'))
        for data in (b'ORIGINAL', b'orig', b''):
            self.pack.write_bytes(data)
            self.assertFalse(reuse(self.pack, stamp, 'key'))

    def test_missing_new_output_cannot_revalidate_old_pack(self):
        directory = self.root / 'air-cache'
        directory.mkdir()
        old = self.pack.rename(directory / self.pack.name)
        stamp = directory / 'inputs.sha256'
        stamp.write_text('previous\n')
        argv = ['air-cache.py', '--output', str(self.root), '--inputs', str(self.root),
                '--metallib-root', str(self.root)]
        with (mock.patch.object(sys, 'argv', argv),
              mock.patch.dict(AIR['main'].__globals__, build_worker=mock.Mock()),
              mock.patch.object(runpy, 'run_path', return_value={'pack_dir': lambda *_: (1, 8, 'bad')})):
            with self.assertRaises(FileNotFoundError):
                AIR['main']()
        self.assertFalse(stamp.exists())
        self.assertEqual(old.read_bytes(), b'original')

    def test_no_digest_ignores_leftover_pack(self):
        with mock.patch.dict('os.environ', MACOS_SDK='/sdk'):
            main = runpy.run_path(str(ROOT / 'tools/build-support/graphics.py'))['main']
        plugin = self.root / 'NativeAdrenoMetal'
        plugin.touch()
        directory = self.root / 'air-cache'
        directory.mkdir()
        self.pack.rename(directory / self.pack.name)
        with (mock.patch.dict(main.__globals__, BASE=self.root, NATIVE_METAL=self.root,
                              GFX=self.root / 'graphics'),
              mock.patch.object(sys, 'argv', ['graphics.py']),
              mock.patch.object(subprocess, 'run', side_effect=RuntimeError) as run):
            with self.assertRaises(RuntimeError):
                main()
            self.assertNotIn('--air-cache-pack', run.call_args.args[0])

    def test_mismatch_stops_before_signing(self):
        prepare = runpy.run_path(str(ROOT / 'userland/metal/prepare-bundle.py'))['prepare']
        contents = self.root / 'template/Contents'
        (contents / 'MacOS').mkdir(parents=True)
        (contents / 'Info.plist').write_bytes(plistlib.dumps({'CFBundleExecutable': 'driver'}))
        with mock.patch.object(subprocess, 'run') as sign:
            with self.assertRaisesRegex(ValueError, 'digest mismatch'):
                prepare(contents.parent, self.pack, self.root / 'output', 'signer',
                        air_cache_pack=self.pack, air_cache_sha256='0' * 64)
            sign.assert_not_called()


if __name__ == '__main__':
    unittest.main()
