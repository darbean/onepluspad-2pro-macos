#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Summarize GPU frame intervals, preemption and DDR requests by trace second."""
import argparse
import csv
import struct
import sys
from collections import defaultdict
from pathlib import Path


def rows(data):
    magic, version, size, cap, _, num, den, _, count, _ = struct.unpack_from('<8I2Q', data)
    if (magic, version, size) != (0x31525445, 2, 24) or not num or not den or len(data) != 48 + size * cap:
        raise ValueError('expected a complete v2 Erhai GPU ring')
    events = sorted(e for e in struct.iter_unpack('<Q4I', data[48:]) if e[0])
    if not events or not count:
        return
    bins = defaultdict(lambda: defaultdict(list))
    for tick, kind, a, b, c in events:
        sec = (tick - events[0][0]) * num // (den * 10**9)
        bins[sec][kind].append((a, b, c))

    def pct(values, n=95):
        values = sorted(values)
        return values[len(values)*n//100] if values else ''

    for sec, group in bins.items():
        frames, switches, ddr = group[7], group[10], group[11]
        yield [sec, len(frames), pct(b for _, b, _ in frames), sum(b > c for _, b, c in frames),
               pct((a >> 16 for a, _, _ in group[8]), 50), len(switches),
               pct(b for a, b, _ in switches if a == 0), pct(b for a, b, _ in switches if 1 <= a <= 3),
               pct(c for _, _, c in switches), pct(a for a, _, _ in ddr), pct(b for _, b, _ in ddr),
               max((c for _, _, c in ddr), default=''), pct(a for a, _, _ in group[12]),
               pct(b for _, b, _ in group[12]), max((c for _, _, c in group[12]), default=''),
               pct(b for _, b, c in group[15] if c == 0)]


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('gpu', type=Path)
    args = parser.parse_args()
    out = csv.writer(sys.stdout)
    out.writerow('second frames frame_p95_us late median_mhz switches desktop_wait_p95_us app_wait_p95_us switch_p95_us host_avg_vote_p95_kBps host_peak_vote_p95_kBps host_failures gpu_bus_p95 gpu_vote_per_channel_p95_kBps gpu_failures dependency_to_submit_p95_us'.split())
    out.writerows(rows(args.gpu.read_bytes()))
