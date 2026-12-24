#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Summarize WindowServer timing and optionally match raw GPU and display rings."""
import argparse
import csv
import statistics
import struct
import sys
from collections import Counter, defaultdict


def ring(path):
    if not path:
        return []
    with open(path, 'rb') as stream:
        header = struct.unpack('<8I2Q', stream.read(48))
        if header[2] != 24:
            raise ValueError('unexpected FrameTrace event size')
        return sorted(row for row in struct.iter_unpack('<Q4I', stream.read()) if row[0])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('trace')
    parser.add_argument('--gpu')
    parser.add_argument('--display')
    args = parser.parse_args()
    submits = {f: (t, pid) for t, k, f, pid, _ in ring(args.gpu) if k == 1}
    swaps = defaultdict(list)
    for _, k, swap, f, _ in ring(args.display):
        if k == 17 and f:
            swaps[f].append(str(swap))
    with open(args.trace, encoding='ascii') as stream:
        header = stream.readline()
        print(header.strip(), file=sys.stderr)
        meta = dict(pair.split('=') for pair in header.split()[1:])
        ms = int(meta['numer']) / int(meta['denom']) / 1e6
        rows = list(csv.DictReader(stream))
    commits = {r['cb']: r for r in rows if r['event'] == 'commit'}
    leaders = {r['cb']: r['value'] for r in rows if r['event'] == 'mergedInto'}
    fences = defaultdict(list)
    starts = defaultdict(list)
    spans = defaultdict(list)
    begins = {}
    first = set()
    for r in rows:
        event, cb, frame = r['event'], r['cb'], r['frame']
        ticks = int(r['ticks'])
        if event == 'begin':
            begins[frame] = ticks
        elif event == 'commit' and frame in begins and frame not in first:
            spans['firstCommit'].append((ticks - begins[frame]) * ms)
            first.add(frame)
        elif event in ('segment', 'tail') and int(r['value']):
            fences[cb].append(int(r['value']))
        elif event.endswith('End') or event == 'drained':
            key = ('drain' if event == 'drained' else event[:-3], cb, r['thread'])
            if starts[key]:
                spans[key[0]].append((ticks - starts[key].pop()) * ms)
        elif event in ('drain', 'captureWait', 'apiCommit', 'apiSubmitWait',
                       'execute', 'waitScheduled', 'waitCompleted'):
            starts[event, cb, r['thread']].append(ticks)
    print('commits per observed frame (including boundaries):',
          Counter(Counter(r['frame'] for r in commits.values()).values()), file=sys.stderr)
    for name, values in sorted(spans.items()):
        print(f'{name} n={len(values)} median_ms={statistics.median(values):.3f}', file=sys.stderr)
    out = csv.writer(sys.stdout)
    out.writerow('frame cb leader ticks draws dispatches blits flags fence gpu_ticks pid swaps'.split())
    for cb, r in commits.items():
        leader = leaders.get(cb, cb)
        for f in fences[leader] or [0]:
            out.writerow([r['frame'], cb, leader, r['ticks'], r['draws'], r['dispatches'],
                          r['blits'], r['flags'], f, *submits.get(f, ('', '')), '|'.join(swaps[f])])


if __name__ == '__main__':
    main()
