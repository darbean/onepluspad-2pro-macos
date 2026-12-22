#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run on the build host against the patched Mesa checkout. --extract-only skips cc."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

PRE = r"""
#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
static bool fail;
#define ralloc(owner, type) ((void)(owner), fail ? NULL : malloc(sizeof(type)))
"""
TEST = r"""
int main(void) {
   enum { N = 1025, P = (N + DISTANCE_PAGE - 1) / DISTANCE_PAGE };
   struct distance_page *start[P] = {0}, *end[P] = {0};
   unsigned dense[N], tmp[N];
   memset(dense, 0xff, sizeof(dense));
   fail = true;
   assert(distance_write(NULL, start, 0, UINT_MAX));
   assert(!distance_write(NULL, start, 0, 1));
   bool progress = false;
   assert(!distance_relax(NULL, end, 128, 0, 1, &progress) && !progress);
   fail = false;
   assert(distance_write(NULL, end, 128, 7));
   dense[128] = 7;
   fail = true;
   assert(!distance_reset(NULL, start, end, P));
   fail = false;
   assert(distance_write(NULL, start, N - 1, 8));
   for (unsigned round = 0; round < 100; round++) {
      assert(distance_reset(NULL, start, end, P));
      memcpy(tmp, dense, sizeof(tmp));
      for (unsigned j = 0; j < N; j++)
         assert(distance_read(start, j) == tmp[j]);
      for (unsigned k = 0; k < 97; k++) {
         unsigned j = (round * 13 + k * 127) % N;
         tmp[j] = k % 3 ? round + k : UINT_MAX;
         assert(distance_write(NULL, start, j, tmp[j]));
      }
      bool expected = false;
      progress = false;
      for (unsigned j = 0; j < N; j++) {
         unsigned offset = round % 2 ? 100000 : 3;
         assert(distance_read(start, j) == tmp[j]);
         if (tmp[j] != UINT_MAX && tmp[j] + offset < dense[j]) {
            dense[j] = tmp[j] + offset;
            expected = true;
         }
         assert(distance_relax(NULL, end, j, tmp[j], offset, &progress));
         assert(distance_read(end, j) == dense[j]);
      }
      assert(expected == progress);
   }
   for (unsigned i = 0; i < P; i++) {
      free(start[i]);
      free(end[i]);
   }
}
"""

def extract(mesa):
    if mesa:
        s = (mesa / 'src/freedreno/ir3/ir3_spill.c').read_text()
    else:
        patch = Path(__file__).resolve().parents[2] / 'tools/native-metal/ir3-spill-oom.patch'
        s = ''.join(line[1:] for line in patch.read_text().splitlines(True)
                    if line.startswith((' ', '+')))
    types = s[s.index('enum { DISTANCE_PAGE'):s.index('struct ra_spill_block_state {')]
    helpers = s[s.index('static unsigned\ndistance_read('):s.index('static bool\ncompute_block_next_distance(')]
    for name in ('distance_read', 'distance_reset', 'distance_write', 'distance_relax'):
        if name not in helpers:
            raise ValueError(name)
    return PRE + types + helpers + TEST

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mesa', type=Path, nargs='?')
    parser.add_argument('--extract-only', action='store_true')
    args = parser.parse_args()
    source = extract(args.mesa)
    if args.extract_only:
        print('Extracted test source only, no C tests run.')
    else:
        with tempfile.TemporaryDirectory() as tmp:
            exe = str(Path(tmp) / 'test')
            subprocess.run([os.getenv('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-x', 'c', '-', '-o', exe],
                           text=True, input=source, check=True)
            subprocess.run([exe], check=True)
