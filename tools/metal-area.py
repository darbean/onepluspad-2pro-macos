# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Sum logical texels per PID for one boot, by GPU start in [start, end).
Supply one EncodedArea log stream (ndjson) and/or one redirected stderr
capture per client, without duplicate captures. Times are mach_absolute_time
ticks. Neither logical area nor overlapping GPU intervals give GPU utilization.
"""
import argparse
import json
import re
from collections import Counter, defaultdict

FIELDS = "passes targets rendered loads stores clears resolves blits".split()
GPU = re.compile(r"gpu (\d+) (\d+)" + "".join(rf" {key} (\d+)" for key in FIELDS))


def records(lines):
    for line in lines:
        if line.startswith("{"):
            event = json.loads(line)
            if (event.get("subsystem"), event.get("category")) != ("org.erhai.TurnipMetal", "EncodedArea"):
                continue
            pid, msg = event["processID"], event["eventMessage"]
        elif line.startswith("EncodedArea pid "):
            _, _, pid, msg = line.split(maxsplit=3)
        else:
            continue
        if msg.startswith("gpu "):
            match = GPU.fullmatch(msg.strip())
            if not match:
                raise ValueError("Incomplete EncodedArea record")
            start, end, *values = map(int, match.groups())
            if end < start:
                raise ValueError("Reversed GPU interval")
            yield int(pid), start, dict(zip(FIELDS, values))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("start", type=int)
    parser.add_argument("end", type=int)
    parser.add_argument("logs", nargs="+")
    args = parser.parse_args()
    if not 0 <= args.start < args.end:
        parser.error("Expected 0 <= start < end")
    totals = defaultdict(Counter)
    for path in args.logs:
        with open(path, encoding="utf-8", errors="replace") as lines:
            for pid, start, values in records(lines):
                if args.start <= start < args.end:
                    totals[pid].update(values, buffers=1)
    if not totals:
        parser.error("No timed command buffers in this interval")
    print(json.dumps(totals, sort_keys=True))


if __name__ == "__main__":
    main()
