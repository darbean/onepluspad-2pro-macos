<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# A830 and CPU profiles on 0.16.0

Base cb8a06f4. Read kern.erhai_power.profile for the requested profile and
Sm8750Thermal joint-effective-mode and joint-invalid-mask for the active one.
0 keeps the upstream policy, 1 selects CPU feedback, 2 GPU feedback, 3
(default) runs both with ring-aware probes, and 4 adds the sensor budget.
A missing or stale sensor drops the additional budget without disabling
profile 3 feedback. Existing thermal ceilings remain in force.

GpuScheduler::ringOf routes Desktop and Awaited to High and Rest to Low.
A830Rings::retired subtracts a switch for power accounting. Do not use it
to infer a missed desktop deadline. With High stuck at 10/12 completed and
Low advancing from 20/23 to 21/23, the aggregate advances from 30 to 31
and a combined progress timer restarts. The High timer must continue.
When both rings drain, a switch alone must not arm a deadline probe.

In profiles 3 and 4 only High backlog enables the half-refresh probe.
An idle GPU still wakes on either ring. Low includes ordinary application
rendering. Pending Low jobs protect work votes from early two-window
release, but three windows of spare capacity still allow downscaling.
Total hardware busy time drives shared throughput. Neither ring depth nor
a switch measures per-ring execution time. Trace kind 9 carries pending
High jobs, pending Low jobs and the backlog boost flag, before caps.

Keep LLCC, DDR votes, UFS holds, display selection and CP fairness unchanged.
On a remote build run GPU OPP, governor, display, ADC and callback tests.
On device compare 0/3/4 at the same power source, temperature and refresh
rate. Record browser intervals separately from primary frames-shown.
Check Low-only compute, desktop scrolling with concurrent compute, video,
idle release, 90/120/144 Hz, external output and sensor fallback. Verify
that Low completions cannot conceal a stalled High ring. Compare GPU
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
the other ring to the switch request and request-to-observed-arrival time.
It excludes time before the scheduler sees a job. Kind 11 records the last
sent host DDR average and peak requests and cumulative send failures.
Kind 12 records the GPU bus level, its per-channel DDR table entry and
cumulative GPU vote failures at the start of the decision. These
requests do not measure DRAM traffic. Use erhai-bench stream 16 4 2 for a
separate short 48 MiB working-set throughput comparison on a cool device.
Neither STREAM nor the host vote measures per-frame GPU bytes. Old dumps
lack these events. A zero event count alone cannot establish zero wait.

[WindowServer measurements on 1c5aa951](measurements/a830-1c5aa951/README.md) include the phase controls, sampled blend runs and untraced display rates.
