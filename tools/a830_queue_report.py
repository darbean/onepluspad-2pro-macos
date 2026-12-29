#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Summarize GPU frame intervals, preemption and DDR requests by trace second."""
import argparse
import csv
import struct
import sys
from collections import defaultdict
from pathlib import Path


def ring(data, stopped=False):
    magic, version, size, cap, on, num, den, _, count, now = struct.unpack_from('<8I2Q', data)
    if (magic, version, size) != (0x31525445, 2, 24) or not cap or not num or not den or len(data) != 48 + size * cap:
        raise ValueError('expected a complete v2 Erhai GPU ring')
    if stopped and on:
        raise ValueError('stop both rings before correlating')
    events = sorted(e for e in struct.iter_unpack('<Q4I', data[48:]) if 0 < e[0] <= now)
    return (num, den), events if count else []


def rows(data):
    (num, den), events = ring(data)
    if not events:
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


def windows(data):
    """Report raw window votes. Earlier rings did not record the source of the target."""
    _, events = ring(data)
    for tick, kind, a, b, c in events:
        if kind != 8:
            continue
        target = (450 if c & (1 << 9) else 750) if c & (1 << 10) else None
        yield [tick, a >> 16, a & 0xffff, target, b >> 16, b & 0xffff, c >> 16,
               c & 15, (c >> 4) & 1, (c >> 5) & 1, (c >> 6) & 1, (c >> 8) & 1]


def interrupts(data):
    """A skipped register read gives no evidence of the IFPC setting."""
    _, events = ring(data)
    for tick, kind, _, _, flags in events:
        if kind != 4:
            continue
        active = bool(flags & 2)
        yield [tick, int(active), flags & 1 if active else None, flags >> 16 if active and flags & 1 else None]


def unique(entries):
    result = {}
    for key, value in entries:
        result[key] = None if key in result else value
    return result


def presented(data, display):
    """Same boot only. Emit one row per desktop input, or a blank source if unknown."""
    clock, events = ring(data, True)
    other, screen = ring(display, True)
    if clock != other:
        raise ValueError('incompatible trace clocks')
    submit = unique((a, (t, c)) for t, k, a, _, c in events if k == 1 and 0 <= c <= 3)
    retired = unique((a, t) for t, k, a, _, _ in events if k == 2)
    owner = unique((a, b) for _, k, a, b, c in events if k == 15 and submit.get(a) and c == (submit[a][1] or 0x100))
    queue = unique((a, b | c << 32) for _, k, a, b, c in events if k == 13)
    value = unique((a, b | c << 32) for _, k, a, b, c in events if k == 14)
    jobs = [(a, b, c) for _, k, a, b, c in events if k == 32]
    tokens = unique((b, a) for a, b, _ in jobs)
    job = unique((a, (b, c)) for a, b, c in jobs)
    reads = defaultdict(list)
    for t, kind, reader, surface, writer in events:
        if kind == 33:
            reads[reader].append((t, surface, writer))
    ready = unique((a, (t, b, c)) for t, k, a, b, c in screen if k == 18)
    for shown, kind, content, flags, _ in screen:
        if kind != 21 or flags & 3 != 3 or not ready.get(content):
            continue
        when, fence, status = ready[content]
        sent = submit.get(fence)
        if status & 7 != 7 or not sent or sent[1] != 0 or not sent[0] <= when <= shown:
            continue
        frame = [content, fence, owner.get(fence), queue.get(fence), value.get(fence), sent[0], when, shown]
        token, count = job.get(fence) or (0, 0)
        inputs = reads.get(token, [])
        if not token or tokens.get(token) != fence or not inputs or len(inputs) != count or any(t > sent[0] for t, _, _ in inputs):
            yield frame + [None] * 5
            continue
        for _, surface, writer in inputs:
            source = tokens.get(writer)
            start = submit.get(source)
            info = job.get(source)
            if not writer or not start or not info or info[1] == 0xffffffff or start[0] > sent[0] or source == fence:
                yield frame + [surface] + [None] * 4
                continue
            # An exact retire event can be absent when several fences were retired together.
            end = retired.get(source)
            yield frame + [surface, source, owner.get(source), start[0], end if end and end >= start[0] else None]


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('gpu', type=Path)
    group = parser.add_mutually_exclusive_group()
    group.add_argument('--display', type=Path, help='correlate with a stopped display ring from the same boot')
    group.add_argument('--interrupts', action='store_true', help='show GX and IFPC observations at GPU interrupts')
    group.add_argument('--windows', action='store_true', help='emit raw DCVS votes and the selected busy target')
    args = parser.parse_args()
    out = csv.writer(sys.stdout)
    if args.interrupts:
        out.writerow('tick gx_observed_on ifpc_enabled keep_alive_us'.split())
        out.writerows(interrupts(args.gpu.read_bytes()))
    elif args.windows:
        out.writerow(('tick clock_mhz busy_permille target_permille work_mhz frame_mhz peak_mhz '
                      'reason older_peak missed recoverable adaptive').split())
        out.writerows(windows(args.gpu.read_bytes()))
    elif args.display:
        out.writerow(('content fence pid queue value submit_tick ready_tick shown_tick surface writer_fence '
                      'writer_pid writer_submit_tick writer_retire_tick').split())
        out.writerows(presented(args.gpu.read_bytes(), args.display.read_bytes()))
    else:
        out.writerow('second frames frame_p95_us late median_mhz switches desktop_wait_p95_us app_wait_p95_us switch_p95_us host_avg_vote_p95_kBps host_peak_vote_p95_kBps host_failures gpu_bus_p95 gpu_vote_per_channel_p95_kBps gpu_failures dependency_to_submit_p95_us'.split())
        out.writerows(rows(args.gpu.read_bytes()))
