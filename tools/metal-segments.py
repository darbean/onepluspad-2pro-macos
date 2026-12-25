# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Read a single boot's EncodedSegment debug NDJSON. Capture with log stream
--level debug --style ndjson --predicate 'subsystem == "org.erhai.TurnipMetal"
AND category IN {"EncodedSegment","EncodedPass"}'. Join metal-passes.py
--timeline by pid and serial. Times are mach_absolute_time ticks. Gaps
between command intervals include other work and scheduling, not just waits.
Event-only segments have no timing. Completely lost buffers are invisible.
"""
import argparse
import json


def analyze(lines):
    groups = {}
    for line in lines:
        if not line.startswith("{"):
            continue
        event = json.loads(line)
        if (event.get("subsystem"), event.get("category")) != ("org.erhai.TurnipMetal", "EncodedSegment"):
            continue
        version, *values = event["eventMessage"].split()
        if version != "v1" or len(values) != 8 or not all(x.isdecimal() for x in values):
            raise ValueError("Invalid EncodedSegment record")
        serial, index, count, waits, signals, status, start, end = map(int, values)
        key = event["processID"], serial
        groups.setdefault(key, []).append((index, count, waits, signals, status, start, end))
    for (pid, serial), rows in groups.items():
        result = dict(pid=pid, serial=serial)
        parts = []
        previous = None
        for i, (index, count, waits, signals, status, start, end) in enumerate(sorted(rows)):
            if index != i or count != len(rows) or status not in (0, 1, 2) or end < start:
                break
            if status != 1 and (start or end):
                break
            part = dict(waits=waits, signals=signals, kind=("event", "commands", "unavailable")[status])
            if status == 1:
                part.update(start=start, end=end)
                if previous is not None:
                    part["gap_ticks"] = start - previous
                previous = end
            elif status == 2:
                previous = None
            parts.append(part)
        else:
            result["segments"] = parts
        if "segments" not in result:
            result["incomplete"] = True
        yield result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=argparse.FileType("r"))
    found = False
    for item in analyze(parser.parse_args().log):
        found = True
        print(json.dumps(item))
    if not found:
        parser.error("No EncodedSegment records found")
