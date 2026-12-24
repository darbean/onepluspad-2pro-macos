# SPDX-License-Identifier: BSD-2-Clause-Patent
import csv
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest


class TraceTest(unittest.TestCase):
    def test_split_merge_and_cross_frame_wait(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            trace = root / 'ws.csv'
            trace.write_text("""# numer=125 denom=3 overwritten=0 dropped=0
ticks,thread,frame,cb,event,value,draws,dispatches,blits,flags
100,1,1,0,begin,0,0,0,0,0
24100,1,1,5,commit,1,8,3,1,2
24101,1,1,6,commit,0,2,1,0,4
24102,2,1,5,waitCompleted,0,0,0,0,0
24103,3,1,5,segment,71,0,0,0,0
24104,1,2,0,begin,0,0,0,0,0
24105,3,2,5,tail,72,0,0,0,0
24106,3,2,6,mergedInto,5,0,0,0,0
72102,2,2,5,waitCompletedEnd,0,0,0,0,0
""", encoding='ascii')
            header = struct.pack('<8I2Q', 827479109, 1, 24, 1, 0, 125, 3, 0, 1, 80000)
            gpu, display = root / 'gpu', root / 'display'
            gpu.write_bytes(header + struct.pack('<Q4I', 24104, 1, 72, 199, 1))
            display.write_bytes(header + struct.pack('<Q4I', 24107, 17, 99, 72, 8))
            result = subprocess.run([sys.executable, 'tools/native-metal/ws-trace.py',
                                     trace, '--gpu', gpu, '--display', display],
                                    capture_output=True, text=True, check=True)
            rows = list(csv.DictReader(result.stdout.splitlines()))
            self.assertEqual([r['fence'] for r in rows], ['71', '72', '71', '72'])
            self.assertEqual([r['swaps'] for r in rows], ['', '99', '', '99'])
            self.assertEqual({r['leader'] for r in rows}, {'5'})
            self.assertEqual({r['frame'] for r in rows}, {'1'})
            self.assertEqual(rows[-1]['pid'], '199')
            self.assertIn('firstCommit n=1 median_ms=1.000', result.stderr)
            self.assertIn('waitCompleted n=1 median_ms=2.000', result.stderr)


if __name__ == '__main__':
    unittest.main()
