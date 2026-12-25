# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Summarize one boot's EncodedPass debug NDJSON by PID and pass count.
Capture with log stream --level debug --style ndjson --predicate
'subsystem == "org.erhai.TurnipMetal" AND category == "EncodedPass"'.
Only timed buffers with render passes report. Entirely lost buffers are invisible.
The first active color view is compared within each buffer only. IOSurface
backing does not identify scanout. Repeated views do not prove redundant draws.
"""
import argparse
from collections import Counter, defaultdict
import json

LIMITS = {"v1": 32, "v2": 120}
FIELDS = "width height layers x y w h first active surface load store clear resolve".split()


def summarize(lines, timeline=None):
    buffers = defaultdict(dict)
    for line in lines:
        if not line.startswith("{"):
            continue
        event = json.loads(line)
        if (event.get("subsystem"), event.get("category")) != ("org.erhai.TurnipMetal", "EncodedPass"):
            continue
        version, serial, start, end, total, base, *rows = event["eventMessage"].split()
        if version not in LIMITS:
            raise ValueError("Unknown EncodedPass format")
        key = version, event["processID"], int(serial), int(start), int(end), int(total)
        chunks = buffers[key]
        offset = int(base)
        # Duplicate chunks make the sequence ambiguous.
        if offset in chunks:
            chunks[-1] = []
        chunks[offset] = rows

    groups = defaultdict(Counter)
    for (version, pid, serial, start, end, total), chunks in buffers.items():
        limit = LIMITS[version]
        stats = groups[f"{pid}/{total}"]
        size = min(total, limit)
        if total > limit:
            stats["capped"] += 1
        if (end < start or total <= 0 or set(chunks) != set(range(0, size, 6)) or
                any(len(rows) != min(6, size - offset) for offset, rows in chunks.items())):
            stats["incomplete"] += 1
            continue
        local = Counter()
        first_views = set()
        for index, row in enumerate((r for k in sorted(chunks) for r in chunks[k]), 1):
            values = row.split(",")
            if len(values) != len(FIELDS) or not all(v.isdecimal() for v in values):
                break
            width, height, layers, x, y, w, h, first, active, surface, load, store, clear, resolve = map(int, values)
            if (not min(width, height, layers, w, h) or x + w > width or y + h > height or
                    active > 255 or (surface | load | store | clear | resolve) & ~active or
                    bool(first) != bool(active) or (first and first != index and first not in first_views)):
                break
            if not first:
                local["no_color"] += 1
            else:
                first_views.add(first)
                backing = "surface" if surface & (active & -active) else "non_surface"
                local[backing] += 1
                if first != index:
                    local["reused_first_" + backing] += 1
            local[f"target_{width}x{height}x{layers}"] += 1
            local["full_target" if (width, height) == (w, h) else "partial"] += 1
            local["logical_texels"] += w * h * layers
            for name, mask in zip(FIELDS[-4:], (load, store, clear, resolve)):
                local[name] += bin(mask).count("1")
        else:
            if total <= limit:
                stats.update(local, complete=1)
                if timeline is not None:
                    passes = [dict(zip(FIELDS, map(int, row.split(","))))
                              for offset in sorted(chunks) for row in chunks[offset]]
                    print(json.dumps(dict(pid=pid, serial=serial, start=start, end=end, passes=passes)), file=timeline)
            continue
        stats["incomplete"] += 1
    return groups


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=argparse.FileType("r"))
    parser.add_argument("--timeline", help="New NDJSON file of complete buffers with passes in encoding order")
    args = parser.parse_args()
    if args.timeline:
        with open(args.timeline, "x") as timeline:
            result = summarize(args.log, timeline)
    else:
        result = summarize(args.log)
    if not result:
        parser.error("No EncodedPass records found")
    print(json.dumps(result, indent=2, sort_keys=True))
