# SPDX-License-Identifier: BSD-2-Clause-Patent
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


class AreaTest(unittest.TestCase):
    def test_aligned_sources(self):
        tool = Path(__file__).resolve().parents[2] / "tools/metal-area.py"
        msg = "gpu 10 20 passes 1 targets 4 rendered 3 loads 0 stores 4 clears 1 resolves 0 blits 2"
        event = dict(subsystem="org.erhai.TurnipMetal", category="EncodedArea", processID=1, eventMessage=msg)
        with tempfile.TemporaryDirectory() as root:
            system = Path(root) / "system"
            client = Path(root) / "client"
            system.write_text(json.dumps(event) + "\n")
            client.write_text("EncodedArea pid 2 no-query 0 0\nEncodedArea pid 2 " + msg +
                              "\nEncodedArea pid 2 " + msg.replace("10 20", "20 30") + "\n")
            result = json.loads(subprocess.check_output([sys.executable, tool, "10", "20", system, client]))
            self.assertEqual(set(result), {"1", "2"})
            self.assertEqual(result["1"], result["2"])
            self.assertEqual(result["2"]["buffers"], 1)
            self.assertEqual(result["1"]["rendered"], 3)


if __name__ == "__main__":
    unittest.main()
