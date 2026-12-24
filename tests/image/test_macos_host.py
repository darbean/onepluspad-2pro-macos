# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Tests for macOS host build support (native APFS, ld-classic bridge, LZFSE, deb extraction)."""
import ctypes
import io
import json
import lzma
from pathlib import Path
import errno
import os
import plistlib
import runpy
import shutil
from unittest import mock
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'image'))
sys.path.insert(0, str(REPO / 'tools'))
sys.path.insert(0, str(REPO / 'tools/build-support'))


def _local_apfsprogs_source():
    """A local cached pinned apfsprogs tree, so the mkapfs tests do not need GitHub."""
    for name in ('APFSPROGS_SOURCE', 'APFSPROGS_CACHE'):
        value = os.environ.get(name)
        if value and (Path(value) / 'mkapfs').is_dir():
            return Path(value)
    for pattern in ('build-*/ram-installer/tools/apfsprogs-*', 'build-*/desktop/volumes/tools/apfsprogs-*',
                    'build-*/builder/tools/apfsprogs-*', 'inputs/apfsprogs-*'):
        for path in sorted(REPO.parent.glob(pattern)):
            if (path / 'mkapfs').is_dir() and (path / '.pinned').is_file():
                return path
    return None


def _make_ar(members):
    buf = bytearray(b'!<arch>\n')
    for name, data in members:
        header = (f'{name:<16}{0:<12}{0:<6}{0:<6}{100644:<8}{len(data):<10}`\n').encode('ascii')
        assert len(header) == 60
        buf += header + data
        if len(data) & 1:
            buf += b'\n'
    return bytes(buf)


class DebExtractTest(unittest.TestCase):
    def test_dpkg_extracts_directly_when_available(self):
        import deb_extract
        with tempfile.TemporaryDirectory() as tmp, \
             mock.patch.object(shutil, 'which', return_value='/usr/bin/dpkg-deb'), \
             mock.patch.object(subprocess, 'run') as run:
            root = Path(tmp)
            deb_extract.extract(root / 'fixture.deb', root)
            run.assert_called_once_with(['/usr/bin/dpkg-deb', '-x', root / 'fixture.deb', root], check=True)

    def test_falls_back_to_tarfile_when_dpkg_deb_fails(self):
        import deb_extract
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            tar_buf = io.BytesIO()
            with tarfile.open(fileobj=tar_buf, mode='w') as tar:
                payload = b'erhai-deb-fallback\n'
                info = tarfile.TarInfo('usr/share/erhai/test.txt')
                info.size = len(payload)
                info.mode = 0o644
                tar.addfile(info, io.BytesIO(payload))
            deb = tmp / 'sample.deb'
            deb.write_bytes(_make_ar([
                ('debian-binary', b'2.0\n'),
                ('control.tar.xz', lzma.compress(b'')),
                ('data.tar.xz', lzma.compress(tar_buf.getvalue())),
            ]))
            dest = tmp / 'out'
            failure = subprocess.CalledProcessError(2, ['dpkg-deb'])
            with mock.patch.object(deb_extract.shutil, 'which', return_value='/usr/bin/dpkg-deb'), \
                 mock.patch.object(deb_extract.subprocess, 'run', side_effect=failure):
                deb_extract.extract(deb, dest)
            self.assertEqual((dest / 'usr/share/erhai/test.txt').read_bytes(), b'erhai-deb-fallback\n')

    def test_extracts_ar_deb_without_dpkg_deb(self):
        import deb_extract
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            tar_buf = io.BytesIO()
            with tarfile.open(fileobj=tar_buf, mode='w') as tar:
                payload = b'erhai-deb-test\n'
                info = tarfile.TarInfo('usr/share/erhai/test.txt')
                info.size = len(payload)
                info.mode = 0o644
                tar.addfile(info, io.BytesIO(payload))
            data_xz = lzma.compress(tar_buf.getvalue())
            deb = tmp / 'sample.deb'
            deb.write_bytes(_make_ar([
                ('debian-binary', b'2.0\n'),
                ('control.tar.xz', lzma.compress(b'')),
                ('data.tar.xz', data_xz),
            ]))
            dest = tmp / 'out'
            with mock.patch.object(deb_extract.shutil, 'which', return_value=None):
                deb_extract.extract(deb, dest)
            self.assertEqual((dest / 'usr/share/erhai/test.txt').read_bytes(), b'erhai-deb-test\n')


class TrustGateVirtioFSTest(unittest.TestCase):
    def test_root_matches_across_darwin_virtiofs_mount(self):
        import trust_gate
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / 'root.img'
            root.write_bytes(b'SHNGROOT' + b'\x01' * 4089)
            st = trust_gate.root_stat(root)
            digest = trust_gate.file_sha256(root)
            inv = {'root_stat': st, 'root_platform': 'darwin', 'root_sha256': digest}
            self.assertTrue(trust_gate.root_matches(inv, root))
            with mock.patch.object(trust_gate.sys, 'platform', 'linux'):
                self.assertFalse(trust_gate.root_matches({**inv, 'root_sha256': '0' * 64}, root))
            # Simulated VirtioFS mount in a Linux container changes st_dev/st_ino only.
            virtio_stat = [999, 13731, st[2], st[3]]
            with mock.patch.object(trust_gate, 'root_stat', return_value=virtio_stat), \
                 mock.patch.object(trust_gate.sys, 'platform', 'linux'):
                self.assertTrue(trust_gate.root_matches(inv, root))
                # Any size, mtime, header or platform mismatch must still be rejected.
                self.assertFalse(trust_gate.root_matches({**inv, 'root_platform': 'linux'}, root))
                self.assertFalse(trust_gate.root_matches({**inv, 'root_sha256': '0' * 64}, root))
                self.assertFalse(trust_gate.root_matches({**inv, 'root_sha256': ''}, root))
                self.assertFalse(trust_gate.root_matches({**inv, 'root_stat': [st[0], st[1], st[2] + 1, st[3]]}, root))
                self.assertFalse(trust_gate.root_matches({**inv, 'root_stat': [st[0], st[1], st[2], st[3] + 1]}, root))
                with root.open('r+b') as changed:
                    changed.seek(4096)
                    changed.write(b'X')
                self.assertFalse(trust_gate.root_matches(inv, root))
            # On darwin itself, synthetic dev/ino differences must never be accepted.
            with mock.patch.object(trust_gate, 'root_stat', return_value=virtio_stat), \
                 mock.patch.object(trust_gate.sys, 'platform', 'darwin'):
                self.assertFalse(trust_gate.root_matches(inv, root))


@unittest.skipUnless(sys.platform == 'darwin', 'macOS host tests')
class TrustGateDigestCacheTest(unittest.TestCase):
    def test_stable_digest_cached_reuses_and_invalidates(self):
        import trust_gate
        with tempfile.TemporaryDirectory() as folder:
            image = Path(folder) / 'disk.img'
            image.write_bytes(b'first')
            stamp, digest = trust_gate.stable_digest_cached(image)
            cache = image.parent / '.root-digest.json'
            self.assertTrue(cache.is_file())
            with mock.patch.object(trust_gate, 'stable_digest', side_effect=AssertionError('cache miss')):
                self.assertEqual(trust_gate.stable_digest_cached(image), (stamp, digest))
            image.write_bytes(b'second')
            stamp2, digest2 = trust_gate.stable_digest_cached(image)
            self.assertNotEqual(digest2, digest)
            self.assertEqual(stamp2, trust_gate.input_stamp(image.stat()))


class MacOSHostSupportTest(unittest.TestCase):
    def test_lzfse_uses_native_libcompression(self):
        import types
        injected = {}
        try:
            import apple_aea
        except ModuleNotFoundError as exc:
            if exc.name != 'cryptography':
                raise
            # Stub cryptography submodules so _Lzfse can be tested before cryptography is installed.
            for mod in (
                'cryptography',
                'cryptography.hazmat',
                'cryptography.hazmat.primitives',
                'cryptography.hazmat.primitives.serialization',
                'cryptography.hazmat.primitives.asymmetric',
                'cryptography.hazmat.primitives.asymmetric.ec',
                'cryptography.hazmat.primitives.ciphers',
                'cryptography.hazmat.primitives.ciphers.aead',
            ):
                injected[mod] = sys.modules.get(mod)
                m = types.ModuleType(mod)
                if mod.endswith('.primitives'):
                    m.serialization = object()
                elif mod.endswith('.asymmetric'):
                    m.ec = object()
                elif mod.endswith('.ciphers'):
                    m.Cipher = m.algorithms = m.modes = object()
                elif mod.endswith('.aead'):
                    m.AESGCM = object()
                sys.modules[mod] = m
            import apple_aea
        try:
            lib = ctypes.CDLL('/usr/lib/libcompression.dylib')
            enc = lib.compression_encode_buffer
            enc.restype = ctypes.c_size_t
            enc.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_char_p,
                            ctypes.c_size_t, ctypes.c_void_p, ctypes.c_int]
            sample = b'OnePlus Pad 2 Pro native macOS build! ' * 512
            out = ctypes.create_string_buffer(len(sample) + 4096)
            packed_len = enc(out, len(out), sample, len(sample), None, 0x801)
            self.assertGreater(packed_len, 0)
            decoder = apple_aea._Lzfse()
            self.assertEqual(decoder(out.raw[:packed_len], len(sample)), sample)
        finally:
            if injected:
                sys.modules.pop('apple_aea', None)
                for mod, old in injected.items():
                    if old is None:
                        sys.modules.pop(mod, None)
                    else:
                        sys.modules[mod] = old

    def test_darwin_mkapfs_scratch_consumers(self):
        import apfs_macos
        import apfs_vm
        import build_volumes
        import system_disk
        import uuid

        subprocess.run([sys.executable, '-I', apfs_macos.__file__, '--help'],
                       stdout=subprocess.DEVNULL, check=True)
        source = _local_apfsprogs_source()
        if source is None:
            self.skipTest('local apfsprogs cache not available')
        with tempfile.TemporaryDirectory() as folder, apfs_macos.mkapfs(source) as binary:
            commit = apfs_vm.Tools(folder).lock['apfsprogs']['commit']
            self.assertEqual(subprocess.check_output([binary, '-v'], text=True).strip(), 'mkapfs ' + commit[:8])
            tools = system_disk.volume_tools(binary)

            # Exercise the actual consumers, which add their Linux-only namespace prefix only on Linux.
            def native(command, **options):
                prefix = ['unshare', '-r'] if sys.platform != 'darwin' else []
                self.assertEqual(command[:len(prefix) + 1], [*prefix, str(binary)])
                return subprocess.run(command[len(prefix):], **options)

            tools.subprocess = mock.Mock(run=native, DEVNULL=subprocess.DEVNULL)
            ids = build_volumes.UUID
            for index, sensitive in enumerate((True, False)):
                volume = tools.empty_volume(Path(folder) / f'empty-{index}.img', 'Data', sensitive, ids['Data'])
                self.assertEqual(volume.name, 'Data')
                sb = volume.apsb
                self.assertEqual(sb[tools.APSB_UUID:tools.APSB_UUID + 16], uuid.UUID(ids['Data']).bytes)
                self.assertEqual(sb[tools.APSB_NAME:tools.APSB_NAME + 5], b'Data\0')
                self.assertEqual(tools.u64(sb, tools.APSB_INCOMPAT) & 1, not sensitive)
                # APFS Reference: btree_node_phys_t, kvloc_t and j_inode_val_t.owner/group.
                owners = []
                for node in volume.fs_nodes:
                    if node.level:
                        continue
                    for ko, _, vo, _ in node.records:
                        if tools.u64(node.data, ko) == (3 << 60) | 2:
                            owners.append(struct.unpack_from('<II', node.data, vo + 72))
                self.assertEqual(owners, [(0, 0)])
            path = Path(folder) / 'isc.img'
            with path.open('xb') as stream:
                stream.truncate(system_disk.ISC_BYTES)
            subprocess.run([binary, '-L', 'xART', '-u', ids['xART'], path], check=True)
            image = tools.Image(path)
            self.addCleanup(image.handle.close)
            self.addCleanup(image.map.close)
            container = tools.Container(image)
            self.assertEqual(tools.u64(container.sb, 40) * tools.PAGE, system_disk.ISC_BYTES)
            (_, _, _, sb), = container.volumes()
            self.assertEqual(sb[tools.APSB_UUID:tools.APSB_UUID + 16], uuid.UUID(ids['xART']).bytes)
        self.assertFalse(binary.exists())

    def test_darwin_mkapfs_rejects_non_scratch_targets(self):
        import apfs_macos
        source = _local_apfsprogs_source()
        if source is None:
            self.skipTest('local apfsprogs cache not available')
        with tempfile.TemporaryDirectory() as folder, self.assertRaisesRegex(RuntimeError, 'abort'):
            with apfs_macos.mkapfs(source) as binary:
                image = Path(folder) / 'scratch'
                image.write_bytes(b'preserve' * (1 << 17))
                before = image.read_bytes()
                link = image.with_suffix('.link')
                link.symlink_to(image)
                fifo = image.with_suffix('.fifo')
                os.mkfifo(fifo)
                tiny = image.with_suffix('.tiny')
                tiny.write_bytes(b'small')
                for args in ([link], [fifo], [tiny], [folder], ['-F', image, image], ['-B', '0', image], [image, '0']):
                    with self.subTest(args=args):
                        result = subprocess.run([binary, *args], capture_output=True)
                        self.assertGreater(result.returncode, 0)
                os.link(image, image.with_suffix('.alias'))
                self.assertGreater(subprocess.run([binary, image], capture_output=True).returncode, 0)
                self.assertEqual(image.read_bytes(), before)
                self.assertEqual(tiny.read_bytes(), b'small')
                raise RuntimeError('abort')
        self.assertFalse(binary.exists())

    def test_apfs_format_check_and_scan(self):
        import apfs_macos
        import trust_gate
        target_uuid = '8846FE78-2910-4297-AF97-D59BB6F8FC16'
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            vol = tmp / 'project.img'
            with vol.open('wb') as f:
                f.truncate(64 << 20)
            apfs_macos.format_volume(vol, 'Project', target_uuid)
            apfs_macos.check_volume(vol)
            # Exercise the same fixed scanner and mount path under the test user's privileges.
            with mock.patch.object(apfs_macos, '_helper_command', side_effect=lambda cmd, *args:
                                   [sys.executable, '-I', apfs_macos.__file__, cmd, *map(str, args)]):
                inv_out = tmp / 'Project.inventory'
                apfs_macos.scan_images([(vol, 'Project')], [inv_out], tmp / 'scan.log')
            records = trust_gate.inventory_records(inv_out)
            self.assertEqual(records, [])


class BuildBoundariesTest(unittest.TestCase):
    def test_seed_joins_the_data_template_accounts_and_refuses_a_taken_one(self):
        import seed_settings as seed
        originals = {seed.STAFF: plistlib.dumps(dict(name=['staff'], gid=['20'])),
                     seed.ADMIN: plistlib.dumps(dict(name=['admin'], gid=['80'], users=['root']))}
        seeded = {path: data for path, data, _, _, _ in seed.files({'user': 'alice', 'password': 'pw'}, originals)}
        self.assertEqual(plistlib.loads(seeded[seed.USERS + '/alice.plist'])['uid'], ['501'])
        self.assertEqual(plistlib.loads(seeded[seed.ADMIN])['users'], ['root', 'alice'])
        self.assertEqual(plistlib.loads(seeded[seed.STAFF])['gid'], ['20'])
        for name, uid in [('alice', '502'), ('someone', '501')]:
            originals[seed.USERS + '/existing.plist'] = plistlib.dumps(dict(name=[name], uid=[uid]))
            with self.assertRaisesRegex(ValueError, 'user name alice or UID 501 already present'):
                list(seed.files({'user': 'alice', 'password': 'pw'}, originals))

    def test_macos_host_only_builds_project_and_requires_a_window_for_system_scans(self):
        import apfs_macos
        import build_volumes

        def helper(*args):
            return subprocess.run([sys.executable, '-I', apfs_macos.__file__, *args], capture_output=True, text=True)
        # The helper stages, checks and scans the project image ...
        self.assertIn('the following arguments are required: disk, overlay_tar', helper('project').stderr)
        self.assertIn('the following arguments are required: disk, overlay_tar, mounts_file', helper('verify-project').stderr)
        self.assertIn('the following arguments are required: image, label', helper('scan').stderr)
        # A standalone scan cannot select system volumes. Section scans cannot write them.
        for label in ('OS', 'Preboot', 'Data'):
            self.assertIn('required: offset, size, expected', helper('scan-system', 'disk.img', label).stderr)
        self.assertIn("invalid choice: 'Project'", helper('scan-system', 'disk.img', 'Project').stderr)
        for command in ('system', 'data', 'cryptex', 'verify-system', 'verify-data', 'prefs'):
            with self.subTest(command=command):
                result = helper(command)
                self.assertEqual(result.returncode, 2)
                self.assertIn(f"invalid choice: '{command}'", result.stderr)
        for label in ('OS', 'SystemOS', 'Data'):
            with self.subTest(label=label):
                self.assertIn(f"invalid choice: '{label}'", helper('scan', 'root.img', label).stderr)
        self.assertEqual(sorted(apfs_macos.LAYOUT), ['apfs', 'archive'])
        import apfs_vm
        with tempfile.TemporaryDirectory() as folder:
            work = Path(folder)
            # Without a guest kit a Mac refuses the system disk before it writes anything.
            with mock.patch.object(apfs_vm, 'DARWIN', True), mock.patch.dict(os.environ, {'APFS_GUEST_KIT': ''}), \
                 mock.patch.object(sys, 'platform', 'darwin'), \
                 mock.patch.object(sys, 'argv', ['build_volumes.py', 'Disk', str(work / 'cache'), str(work)]), \
                 self.assertRaisesRegex(apfs_vm.Failed, 'set APFS_GUEST_KIT'):
                build_volumes.main()
            self.assertEqual(list(work.iterdir()), [])

    def test_darwin_scan_rejects_root_changed_during_scan(self):
        import apfs_macos
        import trust_gate
        with tempfile.TemporaryDirectory() as folder:
            work = Path(folder)
            root, seed = work / 'root.img', work / 'seed.img'
            root.write_bytes(b'original')
            seed.write_bytes(b'seed')
            times = root.stat()

            def scan_mutating_root(_targets, outputs, _log):
                root.write_bytes(b'modified')
                os.utime(root, ns=(times.st_atime_ns, times.st_mtime_ns))
                for target in outputs:
                    target.write_bytes(b'MACHINV1' + bytes(20))

            with mock.patch.object(sys, 'platform', 'darwin'), \
                 mock.patch.object(apfs_macos, 'system_targets', return_value=[(root, 'OS', 0, 8, 'uuid')]), \
                 mock.patch.object(trust_gate, 'regions', return_value=(0, [])), \
                 mock.patch.object(apfs_macos, 'scan_images', side_effect=scan_mutating_root), \
                 self.assertRaisesRegex(ValueError, 'image changed while building its trust inventory'):
                trust_gate.scan(root, seed, work, None)
            self.assertFalse((work / 'inventory.json').exists())

    def _disk(self, work):
        import build_volumes
        import system_disk
        disk = work / 'disk.img'
        size = 64 << 30
        with disk.open('xb') as stream:
            stream.truncate(size)
        offset, length = system_disk.geometry(size)[1]
        ids = dict(build_volumes.UUID, System='00000000-0000-4000-8000-000000000001')
        roles = {'Data': 64, 'Preboot': 16, 'System': 1, 'VM': 8}
        volumes = [dict(role=role, uuid=ids[name]) for name, role in roles.items()]
        layout = dict(offset=offset, size=length, volumes=volumes)
        (work / 'disk.json').write_text(json.dumps(dict(main=layout)))
        return disk, layout

    def test_darwin_inventory_targets_and_readback(self):
        import trust_gate
        import apfs_macos as ap
        with tempfile.TemporaryDirectory() as folder, mock.patch.object(sys, 'platform', 'darwin'):
            work = Path(folder)
            disk, layout = self._disk(work)
            project = work / 'project.img'
            project.write_bytes(b'packed')
            seed = work / 'seed.img'
            seed.write_bytes(b'seed')

            def scan(targets, outputs, log):
                self.assertEqual([t[1] for t in targets], ['OS', 'Preboot', 'Data', 'Project'])
                self.assertEqual([t[-1] for t in targets[:3]], [layout['volumes'][i]['uuid'] for i in (2, 1, 0)])
                self.assertTrue(all(t[0] == disk for t in targets[:3]))
                self.assertNotEqual(targets[-1][0], disk)
                for target, out in zip(targets, outputs, strict=True):
                    path = f'/image/{target[1]}/shader'.encode()
                    out.write_bytes(b'MACHINV1' + struct.pack('<5I', len(path), 0x1000013, 0, 13, 0) + path + bytes(20))

            with mock.patch.object(ap, 'scan_images', side_effect=scan), \
                 mock.patch.object(trust_gate, 'regions', return_value=(0, [])), \
                 mock.patch.object(trust_gate, 'stable_digest', return_value=(trust_gate.input_stamp(disk.stat()), 'digest')):
                inventory = trust_gate.scan(disk, seed, work, None, project_image=project)
            self.assertEqual([r['path'].split('/')[2] for r in inventory['records']], ['OS', 'Preboot', 'Data', 'Project'])
            root = json.loads((work / 'root-inventory.json').read_text())
            self.assertEqual(root['records'], inventory['records'][:3])
            self.assertFalse(list(work.glob('.scan-*')))

    def test_darwin_refuses_invalid_window_or_roles(self):
        import apfs_macos as ap
        with tempfile.TemporaryDirectory() as folder:
            work = Path(folder)
            disk, layout = self._disk(work)
            for bad in (dict(offset=-512), dict(size=layout['size'] + 512),
                        dict(volumes=layout['volumes'][:-1]), dict(volumes=layout['volumes'] * 2)):
                (work / 'disk.json').write_text(json.dumps(dict(main=layout | bad)))
                with self.assertRaises(ValueError):
                    ap.system_targets(disk)

    def test_darwin_selects_attached_volume_and_detaches_on_error(self):
        import apfs_macos as ap
        with tempfile.TemporaryDirectory() as folder:
            disk, layout = self._disk(Path(folder))
            _, label, offset, size, expected = ap.system_targets(disk)[0]
            entries = [{'dev-entry': '/dev/disk6'},
                       {'dev-entry': '/dev/disk7s2', 'content-hint': ap.APFS_VOLUME_HINT},
                       {'dev-entry': '/dev/disk7s1', 'content-hint': ap.APFS_VOLUME_HINT},
                       {'dev-entry': '/dev/disk7', 'content-hint': ap.APFS_CONTAINER_HINT}]
            vol = dict(DeviceIdentifier='disk7s1', Roles=['System'], APFSVolumeUUID=expected)
            for bad in (None, dict(Roles=['Data']), dict(APFSVolumeUUID=layout['volumes'][0]['uuid']),
                        dict(DeviceIdentifier='disk9s1'), 'duplicate'):
                volumes = [vol, vol] if bad == 'duplicate' else [vol | (bad or {})]
                info = dict(ContainerReference='disk7', PhysicalStores=[dict(DeviceIdentifier='disk6')], Volumes=volumes)
                results = [plistlib.dumps({'system-entities': entries}), plistlib.dumps(dict(Containers=[info]))]
                with mock.patch.object(subprocess, 'check_output', side_effect=results) as attach, \
                     mock.patch.object(ap, '_run') as run:
                    with self.assertRaises(ValueError if bad else InterruptedError):
                        with ap.attach_raw(disk, selection=(label, offset, size, expected)) as (_, _, device):
                            self.assertEqual(device, '/dev/disk7s1')
                            raise InterruptedError
                    command = attach.call_args_list[0].args[0]
                    self.assertIn('-readonly', command)
                    self.assertEqual(command[command.index('-section') + 1], f'{offset // 512},{size // 512}')
                    run.assert_called_once_with(['hdiutil', 'detach', '/dev/disk6'])

    def test_darwin_corrupt_inventory_is_not_published(self):
        import apfs_macos as ap
        import trust_gate
        with tempfile.TemporaryDirectory() as folder, mock.patch.object(sys, 'platform', 'darwin'):
            work = Path(folder)
            disk, _ = self._disk(work)
            seed = work / 'seed.img'
            seed.write_bytes(b'seed')

            def corrupt(targets, outputs, log):
                for path in outputs:
                    path.write_bytes(b'MACHINV1' + bytes(20))
                outputs[-1].write_bytes(b'MACHINV1' + bytes(19))

            with mock.patch.object(ap, 'scan_images', side_effect=corrupt), \
                 mock.patch.object(trust_gate, 'stable_digest', return_value=(trust_gate.input_stamp(disk.stat()), 'digest')), \
                 self.assertRaisesRegex(ValueError, 'truncated inventory'):
                trust_gate.scan(disk, seed, work, None)
            for name in ('inventory.json', 'root-inventory.json'):
                self.assertFalse((work / name).exists())
            self.assertFalse(list(work.glob('.scan-*')))

    def test_darwin_supplied_root_still_requires_binding(self):
        import apfs_macos as ap
        import trust_gate
        with tempfile.TemporaryDirectory() as folder, mock.patch.object(sys, 'platform', 'darwin'):
            work = Path(folder)
            disk, seed, cached = work / 'disk.img', work / 'seed.img', work / 'cached.json'
            disk.write_bytes(b'original')
            seed.write_bytes(b'seed')
            cached.write_text(json.dumps(dict(**trust_gate.root_binding(disk), records=[])))
            with mock.patch.object(ap, 'scan_images') as scan:
                trust_gate.scan(disk, seed, work, None, root_inventory=cached)
                self.assertEqual(scan.call_args.args[0], [])
                disk.write_bytes(b'modified')
                with self.assertRaisesRegex(ValueError, 'Root image changed'):
                    trust_gate.scan(disk, seed, work, None, root_inventory=cached)
                scan.assert_called_once()

    def test_failed_boot_rename_restores_published_payload(self):
        publish = runpy.run_path(str(REPO / 'tools/build'))['publish_boot']
        with tempfile.TemporaryDirectory() as folder, mock.patch.object(sys, 'platform', 'linux'):
            out = Path(folder)
            (out / 'boot-inputs').mkdir()
            stage = out / 'stage'
            stage.mkdir()
            payload = out / 'BOOT.BIN'
            payload.write_bytes(b'previous payload')
            boot = out / 'boot.img'
            boot.write_bytes(b'previous boot')
            (stage / 'BOOT.BIN').write_bytes(b'candidate payload')
            with self.assertRaises(FileNotFoundError):
                publish(stage, out, boot.name, esp=True)
            self.assertEqual(payload.read_bytes(), b'previous payload')
            self.assertEqual(boot.read_bytes(), b'previous boot')

    def test_native_scanner_command(self):
        import apfs_macos
        import trust_gate
        with mock.patch.object(sys, 'platform', 'darwin'), self.assertRaisesRegex(ValueError, '--scanner'):
            trust_gate.scan(None, None, None, '/build/scanner')
        from contextlib import nullcontext
        with mock.patch.object(apfs_macos, '_run') as run, \
             mock.patch.object(apfs_macos, 'mount_apfs_image', return_value=nullcontext()):
            apfs_macos._scan_volume(Path('root.img'), 'Project')
        compiler, scan = run.call_args_list
        self.assertEqual(compiler.args[0][0:3], ['/usr/bin/cc', '-O2', REPO / 'image/macho_inventory.c'])
        self.assertEqual(scan.args[0][0], compiler.args[0][-1])

    def test_cleanup_failure_still_unmounts_and_detaches(self):
        import apfs_macos as apfs
        info = plistlib.dumps({'system-entities': [{'dev-entry': '/dev/diskA'},
            {'dev-entry': '/dev/diskB', 'content-hint': apfs.APFS_VOLUME_HINT}]})
        def run(command):
            if 'detach' in command:
                raise OSError('detach failed')
        with tempfile.TemporaryDirectory() as tmp, \
             mock.patch.object(subprocess, 'check_output', return_value=info), \
             mock.patch.object(apfs, '_run', side_effect=run) as calls, \
             mock.patch.object(apfs, '_cleanup_daemon_clutter', side_effect=OSError('dotfile')):
            with self.assertRaisesRegex(OSError, 'dotfile') as exc:
                with apfs.mount_apfs_image('fixture', Path(tmp) / 'm', readonly=False):
                    pass
            self.assertEqual([c.args[0][0] for c in calls.call_args_list], ['mount_apfs', 'umount', 'hdiutil'])
            self.assertIn('detach failed', str(exc.exception.__notes__))

    def test_seek_data_propagates_io_error(self):
        import apfs_macos
        with tempfile.NamedTemporaryFile() as disk:
            disk.truncate(4096)
            with mock.patch.object(os, 'lseek', side_effect=OSError(errno.EIO, 'read error')):
                with self.assertRaises(OSError) as error:
                    apfs_macos._patch_volume_uuid(disk.name, '8846FE78-2910-4297-AF97-D59BB6F8FC16')
                self.assertEqual(error.exception.errno, errno.EIO)


if __name__ == '__main__':
    unittest.main()
