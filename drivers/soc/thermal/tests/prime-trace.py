# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Decode a stopped machdep.erhai_trace_prime ring into one CSV row per transition."""
import csv
import re
import struct
import sys
from pathlib import Path


def decode(data, levels, out):
    magic, version, size, cap, on, num, den, _, count, now = struct.unpack_from('<8I2Q', data)
    if (magic, version, size, on) != (0x31525445, 1, 24, 0) or not den or not cap or len(data) != 48 + cap * size:
        raise ValueError('expected stopped ETR1 ring and complete slots')
    if count > cap:
        print(f'overwritten events: {count - cap}', file=sys.stderr)
    out.writerow('ticks ms_before_read source callback_cpu work_cpu wall_cpu old_khz new_khz compute_khz wall_1024 jump_permille input_floor interactive_floor assessment'.split())
    for i in range(max(0, count - cap), count):
        t, src, a, compute, flags = struct.unpack_from('<Q4I', data, 48 + i % cap * size)
        old, new, cpu, work = a.to_bytes(4, 'little')
        wall, jump = flags & 4095, (flags >> 12) & 4095
        source = {1: 'switch', 2: 'quantum', 3: 'poll', 4: 'input'}[src]
        if new < old:
            reason = 'down'
        elif src == 4:
            reason = 'input'
        elif compute > levels[new - 1]:
            reason = 'compute'
        elif wall * 1000 >= jump * 1024:
            reason = 'jump-review'
        elif (flags >> 24) & 3:
            reason = 'floor-review'
        else:
            reason = 'review'
        out.writerow([t, round((now - t) * num / den / 1e6, 3), source, cpu if src <= 2 else '',
                      work if compute else '', flags >> 26 if wall else '', levels[old], levels[new], compute, wall, jump,
                      (flags >> 24) & 1, (flags >> 25) & 1, reason])


if __name__ == '__main__':
    table = re.search(r'"cpu1-levels-khz" = <([0-9a-fA-F]+)>', Path(sys.argv[2]).read_text())[1]
    levels = [x for x, in struct.iter_unpack('<I', bytes.fromhex(table))]
    decode(Path(sys.argv[1]).read_bytes(), levels, csv.writer(sys.stdout))
