# SPDX-License-Identifier: BSD-2-Clause-Patent
import runpy
import struct
import unittest
from pathlib import Path

rows = runpy.run_path(str(Path(__file__).resolve().parents[2]/'tools/a830_queue_report.py'))['rows']


class QueueReport(unittest.TestCase):
    def test_units_and_absent_samples(self):
        events = [(1, 7, 1100, 9000, 7000), (2, 10, 0, 20, 35), (3, 10, 1, 700, 16),
                  (3, 10, 2, 900, 7), (4, 10, 3, 1200, 8), (4, 15, 1, 610, 0), (4, 15, 1, 3456, 1),
                  (3, 12, 7, 9999, 2), (4, 11, 12000, 34000, 1), (24000001, 8, 900 << 16, 0, 0)]
        data = struct.pack('<8I2Q', 0x31525445, 2, 24, len(events), 0, 125, 3, 0, len(events), 24000002)
        data += b''.join(struct.pack('<Q4I', *e) for e in reversed(events))
        a, b = rows(data)
        self.assertEqual(a, [0, 1, 9000, 1, '', 4, 20, 1200, 35, 12000, 34000, 1, 7, 9999, 2, 610])
        self.assertEqual(b, [1, 0, '', 0, 900, 0, '', '', '', '', '', '', '', '', '', ''])
        with self.assertRaises(ValueError):
            list(rows(data[:-1]))


if __name__ == '__main__':
    unittest.main()
