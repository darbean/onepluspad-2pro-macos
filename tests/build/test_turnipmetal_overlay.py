# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build-owned and explicit TurnipMetal checkouts have different ownership."""
import importlib.util
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

source = Path(__file__).resolve().parents[2] / 'tools/build-support/turnipmetal.py'
spec = importlib.util.spec_from_file_location('turnipmetal', source)
tm = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tm)


class Overlay(unittest.TestCase):
    def test_apply_once_and_keep_the_developer_checkout_intact(self):
        with tempfile.TemporaryDirectory() as tmp, patch.object(tm, 'LOCAL', None):
            root = Path(tmp)
            with patch.object(tm, 'PATCHES', root), patch.dict(os.environ, TURNIPMETAL=tmp):
                def git(*args):
                    return subprocess.check_output(['git', '-C', tmp, *args], text=True).strip()

                git('init', '-q')
                (root / 'queue').write_text('before\n')
                git('add', 'queue')
                tree = git('write-tree')
                (root / 'queues.patch').write_text('--- a/queue\n+++ b/queue\n@@ -1 +1 @@\n-before\n+after\n')
                (root / 'retirement.patch').write_text('--- /dev/null\n+++ b/retire\n@@ -0,0 +1 @@\n+safe\n')
                (root / 'desktop.patch').write_text('--- /dev/null\n+++ b/log\n@@ -0,0 +1 @@\n+active\n')
                with patch.dict(tm.PIN, commit=tree):
                    key = tm.version()
                    with self.assertRaises(SystemExit):
                        tm.prepare(root, local=True)
                    self.assertEqual((root / 'queue').read_text(), 'before\n')
                    self.assertFalse((root / 'log').exists())
                    for _ in range(2):
                        checkout = tm.unpack(root)
                        self.assertEqual(tm.prepare(checkout, local=True), checkout)
                        self.assertEqual((checkout / 'queue').read_text(), 'after\n')
                        self.assertEqual((checkout / 'retire').read_text(), 'safe\n')
                        self.assertEqual((checkout / 'log').read_text(), 'active\n')
                    retire = root / 'retirement.patch'
                    original = retire.read_bytes()
                    retire.write_bytes(original.replace(b'+safe', b'+other'))
                    self.assertNotEqual(tm.version(), key)
                    with self.assertRaises(SystemExit):
                        tm.prepare(checkout, local=True)
                    retire.write_bytes(original)
                    (root / 'desktop.patch').write_text('--- /dev/null\n+++ b/log\n@@ -0,0 +1 @@\n+changed\n')
                    self.assertNotEqual(tm.version(), key)
                    with self.assertRaises(SystemExit):
                        tm.prepare(checkout, local=True)


if __name__ == '__main__':
    unittest.main()
