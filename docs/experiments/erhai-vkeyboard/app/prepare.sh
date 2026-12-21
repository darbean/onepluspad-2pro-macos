#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Extract source only. This step never compiles, runs the app, or changes TCC.
set -eu
cd "$(dirname "$0")"
archive=ErhaiKeyboard-0.1.0.zip
echo "a3d1ae62021d3caa09911e89e82f6baa282be10c750930b56aa8e1788e4662d7  $archive" | shasum -a 256 -c - >&2
stage=$(mktemp -d "${TMPDIR:-/tmp}/erhai-keyboard.XXXXXXXX")
unzip -q "$archive" 'ErhaiKeyboard/Source/*' -d "$stage"
src="$stage/ErhaiKeyboard/Source"
patch -F 0 -d "$src" -p1 < post-event.patch >&2
plutil -lint "$src/Info.plist" >&2
printf '%s\n' "$src"
