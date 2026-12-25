# SPDX-License-Identifier: BSD-2-Clause-Patent
import json
from pathlib import Path
import runpy
import unittest

summarize = runpy.run_path(str(Path(__file__).resolve().parents[2] / "tools/metal-passes.py"))["summarize"]
ROW = "100,80,1,0,0,100,80,1,3,2,1,3,2,0"


def event(pid, total, offset, rows):
    return json.dumps(dict(subsystem="org.erhai.TurnipMetal", category="EncodedPass", processID=pid,
                           eventMessage=f"v1 7 100 200 {total} {offset} " + " ".join(rows)))


class PassTest(unittest.TestCase):
    def test_views(self):
        partial = "100,80,1,5,6,30,40,1,1,0,1,1,0,0"
        depth = "100,80,1,0,0,100,80,0,0,0,0,0,0,0"
        result = summarize([event(1, 3, 0, [ROW, partial, depth]), event(2, 3, 0, [ROW] * 3)])
        stats = result["1/3"]
        self.assertEqual(stats["logical_texels"], 17200)
        self.assertEqual(stats["no_color"], 1)
        self.assertEqual(stats["partial"], 1)
        self.assertEqual(stats["store"], 3)
        self.assertEqual(stats["reused_first_non_surface"], 1)
        self.assertEqual(result["2/3"]["reused_first_non_surface"], 2)

    def test_chunks(self):
        def chunks(total):
            return [event(1, total, i, [ROW] * min(6, min(total, 32) - i)) for i in range(0, min(total, 32), 6)]
        rows = chunks(22)
        self.assertEqual(summarize(reversed(rows))["1/22"]["complete"], 1)
        for bad in (rows[1:], rows + rows[:1], [event(1, 22, 0, ["bad"] * 6)] + rows[1:]):
            self.assertEqual(summarize(bad)["1/22"], {"incomplete": 1})
        self.assertEqual(summarize(chunks(33))["1/33"], {"capped": 1})
        broken = chunks(33)[:-1] + [event(1, 33, 30, [ROW, ROW[:-3]])]
        self.assertEqual(summarize(broken)["1/33"], {"capped": 1, "incomplete": 1})
        self.assertEqual(summarize(chunks(33)[:-1])["1/33"], {"capped": 1, "incomplete": 1})


if __name__ == "__main__":
    unittest.main()
