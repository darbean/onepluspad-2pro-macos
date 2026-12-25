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
