# SPDX-License-Identifier: BSD-2-Clause-Patent
import json
from pathlib import Path
import runpy
import unittest

analyze = runpy.run_path(str(Path(__file__).resolve().parents[2] / "tools/metal-segments.py"))["analyze"]


def entry(index, status, start=0, end=0, total=3):
    return json.dumps(dict(processID=187, subsystem="org.erhai.TurnipMetal", category="EncodedSegment",
                           eventMessage=f"v1 5 {index} {total} 1 0 {status} {start} {end}"))


class SegmentTest(unittest.TestCase):
    def test_intervals(self):
        one = next(analyze([entry(0, 1, 10, 20, 1)]))
        self.assertNotIn("gap_ticks", one["segments"][0])
        for begin in (18, 27):
            rows = [entry(0, 1, 10, 20), entry(1, 0), entry(2, 1, begin, 30)]
            parts = next(analyze(reversed(rows)))["segments"]
            self.assertEqual(parts[1]["kind"], "event")
            self.assertEqual(parts[2]["gap_ticks"], begin - 20)
            rows[1] = entry(1, 2)
            self.assertNotIn("gap_ticks", next(analyze(rows))["segments"][2])

    def test_missing_or_duplicate(self):
        rows = [entry(i, 0) for i in range(3)]
        for bad in (rows[1:], rows[:-1], rows + rows[:1], [rows[0], rows[0], rows[2]]):
            self.assertTrue(next(analyze(bad))["incomplete"])


if __name__ == "__main__":
    unittest.main()
