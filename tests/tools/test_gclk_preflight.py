# SPDX-License-Identifier: BSD-2-Clause-Patent
import struct
import sys
import unittest
from unittest.mock import patch
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import gclk_preflight as probe


class Preflight(unittest.TestCase):
    @patch.object(probe.subprocess, 'check_output')
    def test_registry_root(self, read):
        for root in ({'name': 'soc'}, [{'name': 'soc'}]):
            read.return_value = probe.plistlib.dumps(root)
            self.assertEqual(probe.registry(), [{'name': 'soc'}])

    def test_resources(self):
        node = {'compatible': b'qcom,gclk\0'}
        tree = [{'IORegistryEntryChildren': [node]}]
        for order in ('>', '<'):
            node['reg'] = struct.pack(order + '4I', 0x18880400, 8, 0x19880400, 8)
            self.assertEqual(list(probe.resources(tree))[0]['layout'], 'sun-candidate')
        for reg in (b'', struct.pack('<4I', 0x18880401, 8, 0x19880400, 8)):
            node['reg'] = reg
            self.assertEqual(list(probe.resources(tree))[0]['layout'], 'unknown')
        node['compatible'] = b'qcom,gclk-other'
        self.assertEqual(list(probe.resources(tree)), [])

    def test_no_invented_mapping(self):
        rows = probe.baseline({'cpu0-limits-boot-status': 2**64 - 3, 'cpu1-mask': 192})
        self.assertEqual(rows[0]['limits-boot-status'], -3)
        self.assertIsNone(rows[0]['mask'])
        self.assertEqual(rows[1]['mask'], 192)
        self.assertIsNone(rows[1]['current-khz'])


if __name__ == '__main__':
    unittest.main()
