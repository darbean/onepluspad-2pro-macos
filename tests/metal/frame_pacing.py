# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the FramePacing weak hook declarations, lifecycle wiring and link flags."""
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[2]
METAL = ROOT / 'userland/metal/NativeMetal'
FRONTEND = METAL / 'NativeBridgeMetalFrontend.mm'
HEADER = METAL / 'FramePacing.h'
GRAPHICS = ROOT / 'tools/build-support/graphics.py'

EXPECTED_HOOKS = (
    'FPCommandBufferCreated',
    'FPCommandBufferCommitted',
    'FPCommandBufferScheduled',
    'FPCommandBufferCompleted',
)


def between(text: str, start: str, end: str) -> str:
    i = text.index(start)
    return text[i:text.index(end, i + len(start))]


header = HEADER.read_text()
apple = between(header, '#if defined(__APPLE__)', '#endif')
declared = re.findall(r'\bvoid\s+(FPCommandBuffer\w+)\s*\(', apple)
assert tuple(declared) == EXPECTED_HOOKS, declared
for name in EXPECTED_HOOKS:
    assert re.search(rf'void\s+{name}\s*\([^;]*\)\s*__attribute__\(\(weak_import\)\);', apple), name

frontend = FRONTEND.read_text()
assert '#include "FramePacing.h"' in frontend
assert ('static const NmbFramePacingHooks hooks={FPCommandBufferCreated,FPCommandBufferCommitted,'
        'FPCommandBufferScheduled,FPCommandBufferCompleted};') in frontend
assert 'return nmb_frame_pacing_mach_ticks(seconds,info.numer,info.denom);' in frontend
impl = frontend[frontend.index('@implementation NBCommandBuffer'):]

init = between(impl, '- (instancetype)init {', '\n- (void)dealloc')
assert init.index('creationTime=mach_absolute_time()') < init.index('[super init]')
assert 'framePacing.hooks=framePacingHooks()' in init
assert 'framePacing.token=(__bridge void *)self' in init
assert 'framePacing.completed=false' in init
assert 'framePacing.created(creationTime);' in init

dealloc = between(impl, '- (void)dealloc', '\n- (void)own:')
assert 'framePacing.complete(0,0);' in dealloc

commit = between(impl, '- (void)commit {', '// The runtime\'s half')
assert commit.index('framePacing.committed();') < commit.index('ENCODE([self submit]);')

schedule = between(impl, '- (void)didSchedule {', '\n- (void)deliverScheduled')
assert schedule.index('framePacing.scheduled(0,0);') < schedule.index('if(schedpace::held(self))return;')

finish = between(impl, '- (void)finish {', '\n- (void)commit {')
assert 'nmb_command_buffer_gpu_time(_handle,false)' in finish
assert 'nmb_command_buffer_gpu_time(_handle,true)' in finish
assert ('framePacing.complete(framePacingMachTicks(gpuStart),framePacingMachTicks(gpuEnd));') in finish
assert 'self.GPUStartTime' not in finish and 'self.GPUEndTime' not in finish
release = finish.index('if(self.failedLocally) {')
assert finish.index('nmb_command_buffer_gpu_time(_handle,false)') < release
assert finish.index('framePacing.complete(framePacingMachTicks(gpuStart),framePacingMachTicks(gpuEnd));') < release
assert 'else framePacing.complete(0,0);' in finish

graphics = GRAPHICS.read_text()
assert "'-weak_framework', 'FramePacing'" in graphics
assert "'-F' + str(SDK / 'System/Library/PrivateFrameworks')" in graphics
