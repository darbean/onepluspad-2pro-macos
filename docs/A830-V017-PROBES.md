<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# A830 and CPU profiles on 0.17.0

Base 8ba1bacd. Read kern.erhai_power.profile for the requested profile and
Sm8750Thermal joint-effective-mode and joint-invalid-mask for the active one.
0 keeps the upstream policy, 1 selects CPU feedback, 2 GPU feedback, 3
(default) runs both with ring-aware probes, and 4 adds the sensor budget.
A missing or stale sensor drops the additional budget without disabling
profile 3 feedback. Existing thermal ceilings remain in force.

Desktop (ring 0) belongs to the render server. Application work, including
a display dependency, stays on rings 1 through 3 under upstream fairness.
Count the lanes' nonempty jobs under the completion lock. A watchdog NOP
has no job. An empty signal, skipped job or switch cannot advance the
desktop completion count. The hardware still accounts for switches when
deciding whether it is safe to power down.

Only Desktop backlog arms the half-refresh probe in profiles 3 and 4.
Pending application work blocks an early two-window release. Three
windows of spare capacity still allow downscaling. The shared GPU busy
counter drives throughput. Kind 9 gives desktop and total application
depths and the deadline boost flag before caps. Kinds 1, 2, 13 and 14
describe Desktop fences only. For kind 15 the third field distinguishes
desktop dependency observation to submission (0, microseconds including
any subsequent queuing), app submission (1..3, PID) and app retirement
(0x101..0x103, previous fence). The first field is the ring-local fence.
No dependency interval is fed into the governor.

Keep LLCC, DDR votes, UFS holds, display selection and CP fairness unchanged.
On a remote build run GPU OPP, governor, display, ADC and callback tests.
On device compare 0/3/4 at the same power source, temperature and refresh
rate. Record browser intervals separately from primary frames-shown.
Check application-only compute, desktop scrolling with concurrent compute, video,
idle release, 90/120/144 Hz, external output and sensor fallback. Verify
that app completions cannot conceal a stalled Desktop ring. Compare GPU
recovery counters and SCMI errors before and after each run.

## Shared thermal backstop and queue diagnostics

Profiles 3 and 4 sample the five additional channels. Only 4 runs the
predictive allocator. Both apply the strictest ceiling from the stock
zones, the backstop and the allocator. The backstop never requests a rise
or changes charger settings. Its experimental thresholds come from
JointBudget.h, not hardware safety ratings.

The first step starts at 57 C skin, 60 C GPIO2/subboard/XO/MOS, 80 C PMIC,
42 C pack or 50 C connector. A fresh negative discharge current advances
the first step by 2 C for pack, connectors and MOS. Release uses 2 C
hysteresis. The second step is 5 C above the original reference. Power
path and second-step trips apply immediately on observation. Sustained CPU
or GPU work can defer a first board-only step for at most one second.
Release is one step per second at most. Missing channels cannot clear their
own latched trips; a failed channel can keep a cap until fresh data returns.
A missing channel still disables profile 4 prediction.

Read joint-guard as [minimum steps, latched source bitmap, net charge].
Bitmap order is GPIO2, subboard, MOS, PMK, PM, skin, XO, pack, USB and
battery connector. Charge is 1 for net inflow, 0 otherwise, 2 if unknown.
joint-stats retains the separate allocator steps; read cpu0-ceiling-khz,
cpu1-ceiling-khz and gpu-ceiling-khz for applied limits.

Run python3 tools/a830_queue_report.py capture.gpu on a trace dump.
Kind 10 reports the destination, time from first observed pending work on
that destination ring to the switch request and request-to-observed-arrival time.
It excludes time before the scheduler sees a job. Kind 11 records the last
sent host DDR average and peak requests and cumulative send failures.
Kind 12 records the GPU bus level, its per-channel DDR table entry and
cumulative GPU vote failures at the start of the decision. These
requests do not measure DRAM traffic. Use erhai-bench stream 16 4 2 for a
separate short 48 MiB working-set throughput comparison on a cool device.
Neither STREAM nor the host vote measures per-frame GPU bytes. Old dumps
lack these events. A zero event count alone cannot establish zero wait.

[WindowServer measurements on 1c5aa951](measurements/a830-1c5aa951/README.md) include the phase controls, sampled blend runs and untraced display rates.

## WindowServer on the shared Metal 3 and Metal 4 path

The private branch experimental/v017-thermal-probes starts at 8ba1bacd.
It keeps the Darwin host build, the focus keyboard and cover detection.
The [previous probes](A830-V016-PROBES.md) document the older scheduler.
The 1c5aa951 measurements above are historical data. The new image needs
a remote build and a new tablet capture before comparing performance.

Enable the existing GPU trace and org.erhai.metal frame debug log only
for diagnosis. The shared Recording owns queries until completion.
Use the capture, PID, q, last, index and submit to identify one recording.
The index counts traced contributors in the last submission. first can
differ from last if a wait, signal or kernel job size limit split the
commands. The range covers contributing batches and can overlap the
ranges of other recordings. On refusal, release resources only when the
last accepted job on this queue completes or the GPU is lost. Do not divide
batch duration equally. Reject failed, partial and missing samples.
A Metal 4 render pass resumed across recordings executes in its owner.
Both sides mark partial and omit stage detail.
Join stages by n and selected draws by item and pipe within that stage.
Pipe numbers are process-local. A missing index in an older single-buffer
capture carries no information about batching on this release.

Use arm 0 for stage comparisons. Arms 1 and 2 add loop and tile boundaries.
Arm 3 measures runs. Arm 4 splits run index 6 when eligible. Only that
arm records ErhaiShader for the measured hottest textured blend in
each pass, up to 32 draws. Match run to the index in ErhaiHot. Join
ErhaiItem only when ErhaiDraw has a cut and probe equals run. The
older ten-tile A samples had a main winner at index 6 and a later
winner at index 7. No additional timestamp is needed to tell them apart.
These arms are independent of power profiles. The split and timestamp
waits affect timing. Compare untraced display cadence separately.

For valid=1, the backend applied the same constant-budget selection as
tu_emit_program_state and checked the linked stage identifier. safe marks
the reduced-constant variant. instr includes repetitions. preamble and
early describe the IR3 preamble. regs and half report the highest register
index plus one. waves is a compiler limit. cats gives categories 0 through 7.
ss and sy are sync counts. ssStall and syStall are static estimates.
ldp, stp, privateBytes and perWave describe private memory. They cannot
establish spills, cache misses or runtime stall cycles. Discard invalid
or missing shader rows. Never infer shader speed from instruction counts
alone. No shader text, content or addresses are logged.

First check app-only work, simultaneous lanes, idle release and fault
counters with profiles 0, 3 and 4. Then hold power, clocks, display mode
and page content constant for matched main and later passes. Compare
median and P95 main stage time against the 5 ms target, and check the
whole frame against the refresh budget. For intermittent white windows
keep separate Dock, Finder and Spotlight launch samples and visual labels.

### Repeated texture shapes in arm 4

At 514391cd only one of 31 ten-tile foreground samples placed the interior
timestamp just before the final strip textures. The same boundary existed
in 16 samples with focus elsewhere. A change of focus changed the pass
graph too. These counts motivate a sampling choice only.

The selected run still gets at most one interior timestamp per tile.
When the last two or more observed single-plane draws agree on pipeline,
dimensions and pixel format, prefer a cut just before that suffix if it
leaves a prefix. Match the execution order across secondary buffers and
the work of each target draw before compacting the cuts. Otherwise retain
random selection. The query budget and the other arms are unchanged.
In ErhaiItem, targeted=1 marks this selection. Require every item to
agree, reconstruct the boundary, and keep targeted observations separate
from random ones even when the cut happens to be identical.

The prior field is the draw's union of earlier color stores to observed
direct texture memory. Compare its union with ErhaiHot only for a matching
run. Zero cannot exclude earlier writes by another command buffer or process.
A nonzero backing is a process-local import serial for one declared, resolved
direct read from a single-plane, plain IOSurface without copies or coding.
Seed is IOSurfaceGetSeed when the binding is inspected. A zero seed may
be valid. With backing=0 the seed is unavailable. A new import can assign
a different serial to the same surface. Never join serials across processes.
Neither a repeated seed nor the same backing proves unchanged GPU contents,
opacity, absence of indirect reads or safe reuse. No draw is skipped.

Retain the existing visibility and order logs for cold launch tests.
Separate unmodified launches from notification experiments and warm
reactivation. A desktop update near a white sample is not attribution to
a window. Check submissions on all rings for the new process before
considering an application-side change in Metal.

### Per-run composition and import observations

The [30875835 measurements](measurements/a830-30875835/README.md)
include anonymized timing tables, launch ordering and offline charts.

At 49c8faf9 the foreground main pass took 8.172 ms median in 56 arm 0
samples. In 24 arm 4 samples with a verified strip split, six textured
blend runs outside the winner took 3.243 ms median in total. The original
query layout already measured each run across all tiles.

On valid GMEM passes in arms 3 and 4, join ErhaiBlend to ErhaiHot by
capture, PID, q, last, index, submit and n. The run index counts flushes.
Expect one row per textured blend, including zero ticks. Above 32 groups
the entire list is omitted to bound log volume. Keep the totals separate.
Otherwise reject missing or duplicate rows. Sum ticks against ErhaiDraw
m6 and draws, full and clipPx against the ErhaiHot totals. The earliest
run with maximum ticks must match the winner. A split run includes both
sides of the cut. Use arm 0 and untraced updates for performance comparisons.

The sources, prior and blends masks are unions. Full and clipPx describe
scissor rectangles with overlap. Only arm 4 can have checked items.
When items equals draws, pipe names a common pipeline or zero for a
mixed or unknown pipeline. The backed field counts draws with a known
import and maxBacking is their largest serial, zero if none. Multiple
draws can use one import. With shader=1, instr
is the static instruction count for that pipeline, independent of draw
count. No group timings establish opacity, visible pixels or stall cycles.

During tracing ErhaiFrame also describes imports in the recording's hazard
table without a recorded write. The imports field counts those entries, importXor
combines their local serials, newest is the largest serial and newestBytes
its allocation size. A zero count gives three zeros. Registration can
precede execution and excludes residency-only entries. Import order does
not establish first use. Different sets can share a summary. Never infer
content, window identity or safe reuse from these fields.

For cold launches keep the capture's WindowServer PID and the preceding
display update. Order by shown time, match unique fences, reject partial
and shared records and mark gaps. Compare changes around first window
order, the first white sample and recovery. Check log losses and display
pairing coverage separately from dropped screen samples.
