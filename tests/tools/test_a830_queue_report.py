# SPDX-License-Identifier: BSD-2-Clause-Patent
import runpy
import struct
import unittest
from pathlib import Path

report = runpy.run_path(str(Path(__file__).resolve().parents[2]/'tools/a830_queue_report.py'))
rows, presented = report['rows'], report['presented']


def dump(events):
    header = struct.pack('<8I2Q', 0x31525445, 2, 24, len(events), 0, 125, 3, 0, len(events), 100)
    return header + b''.join(struct.pack('<Q4I', *e) for e in reversed(events))


class QueueReport(unittest.TestCase):
    def test_gpu_writer_to_desktop_and_display(self):
        app = (2 << 30) | 7
        events = [(3, 1, app, 889, 2), (4, 15, app, 101, 2), (4, 32, app, 5, 0),
                  (5, 33, 6, 12, 5), (6, 2, app, 0, 0), (7, 1, 7, 345, 0),
                  (8, 32, 7, 6, 1), (8, 15, 7, 222, 256), (9, 15, 7, 15, 0),
                  (9, 13, 7, 31, 1), (9, 14, 7, 24, 0)]
        screen = dump([(11, 18, 3, 7, 7), (14, 21, 3, 3, 0)])
        frame = [3, 7, 222, 2**32 + 31, 24, 7, 11, 14]
        self.assertEqual(list(presented(dump(events), screen)), [frame + [12, app, 101, 3, 6]])
        # A ring can increment beyond its initial 30-bit fence range.
        wrapped = [(t, k, 17 if a == app else a, b, c) for t, k, a, b, c in events]
        self.assertEqual(list(presented(dump(wrapped), screen)), [frame + [12, 17, 101, 3, 6]])
        for missing in (events[1:], events + [events[2]], events + [events[3]]):
            self.assertIsNone(next(presented(dump(missing), screen))[-3])
        self.assertEqual(list(presented(dump(events + [events[5]]), screen)), [])
        # Official firmware has no owner event. Never take the GPU context as a PID.
        stock = next(presented(dump([events[5]]), screen))
        self.assertIsNone(stock[2])
        self.assertEqual(stock[-5:], [None] * 5)

    def test_interrupt_without_gx_does_not_report_ifpc_off(self):
        events = [(1, 4, 0, 0, 0), (2, 4, 1, 1, 2), (3, 4, 1, 1, 3 | (19 << 16))]
        self.assertEqual(list(report['interrupts'](dump(events))),
                         [[1, 0, None, None], [2, 1, 0, None], [3, 1, 1, 19]])

    def test_window_target_is_optional(self):
        events = [(i+1, 8, (400 << 16) | 900, (800 << 16) | 290, (810 << 16) | bits | 0x172)
                  for i, bits in enumerate((0, 1 << 10, 3 << 9))]
        raw = list(report['windows'](dump(events)))
        self.assertEqual([row[3] for row in raw], [None, 750, 450])
        self.assertEqual(raw[-1], [3, 400, 900, 450, 800, 290, 810, 2, 1, 1, 1, 1])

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
