<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Personal SM8750 Prime experiment

This personal image starts with `power_profile=4`, `cooling_hysteresis=0`,
`machdep.sm8750_gpu_fast_down=1` and `machdep.sm8750_gpu_deadline_boost=3`.
For a joint baseline use
`sudo sysctl kern.erhai_power.profile=0`. For CPU-only comparisons change
only `kern.erhai_cpu.power_profile` and leave GPU settings fixed. A custom
combination can read back as -1. Check controls again after sleep and wake.
Use the existing governor
(mode 2). Keep GPU policy and screen brightness fixed. Read both controls
after changing them. Restore the recorded original values after testing.

| power_profile | Target utilization / direct jump | Submitted demand |
|---|---|---|
| 0 | 80% / 90% | Stock |
| 1 | 88% / 95% | Balanced |
| 2 | 92% / 98% | Economy |
| 3 | Adaptive | Stock, observe candidate only |
| 4 | Adaptive | Candidate |

These are trial values. The two filters (8 and 64 ms half-lives) sample
the busiest Prime core's already smoothed wall utilization. Use the economy
pair below 50% slow load, balanced up to 95%, stock above or during a burst.
A fast lead of 20 percentage points can reserve 16 ms from a 48 ms bucket
refilling at about 12%. Rearm within 5 points. This bounds extra headroom,
not time at maximum frequency. Existing input floors, rise-only quantum
updates, hardware rate limits and thermal clamps still apply.

Each profile write starts a new run. Wait for the next thermal poll.
Read `ioreg -rc Sm8750Thermal -d1` and match the mode and generation before
taking deltas. The cpu1-profile-stats array contains, in order:

1. Mode, evaluated requests, lower proposals, burst samples, proposals at max kHz.
2. Target per mille, stock load kHz, interactive floor kHz, input floor kHz.
3. Stock request kHz, suggested kHz, suggested zero-based OPP, run generation.

These count scheduler and poll decisions before commit. Contention and stale
generation tokens fall back to stock and skip accounting. Modes 3 and 4
also skip timestamps older than the last feedback update. Compare cpu1-residency-ms,
current and target kHz, temperatures, frame times and battery energy separately.
Compare 0 with 3 first, then interleave 0/1/2/4 on repeated scroll, fresh
content and playback. Include the first second after stopping the gesture.
Keep cooling_hysteresis at zero during profile comparisons.

Setting cooling_hysteresis to 1 separately delays relaxation of an existing
Prime cooling vote by one second per level. The board already has temperature
hysteresis. No trip changes. Test release with synthetic cooling votes in
thermal-envelope-governor. Do not force thermal trips on the device.

## Joint presets on the personal build

Read `sysctl kern.erhai_power`. Switch with `sudo sysctl kern.erhai_power.profile=3`.
CPU mode 2 and a running GPU governor are required. Save the individual values
before switching. Restore a custom profile with the individual controls.

| profile | Prime | GPU fast down | GPU deadline | Non-input wake |
|---|---|---|---|---|
| 0 | 0 | 0 | 0 | 660 MHz for 80 ms |
| 1 | 4 | 1 | 1 | 660 MHz for 80 ms |
| 2 | 4 | 1 | 2 | 660 MHz for 80 ms |
| 3 (boot) | 4 | 1 | 3 | twice pre-idle policy for 50 ms |

Preset 3 alone adds a Prime ceiling at the next thermal poll (~100 ms).
Two consecutive SCMI fast-channel readings at maximum exclude the top
level. This estimates sustained use and cannot bound exact residency.
A fresh TSENS1 passive peak of 90 C or more excludes the top two levels.
Release one level per second at or below 82 C. Missing temperature pauses
release. A poll observing a different preset or a gap over 250 ms resets history.
Inspect cpu1-feedback-steps alongside cpu1-ceiling-khz and cpu1-current-khz.
Board limits and user caps still win. Thermal pressure tracks board trips.

These personal trial settings use the scroll test stop point, the board CPU
8 C hysteresis and the existing CoolingRelease cadence. The 250 ms gap
allows two normal polls plus jitter. On 69c7ce7 a short scroll coincided
with 100.8 C and another peak occurred outside scrolling. Compare with
69c7ce7 preset 3 at fixed brightness and battery conditions, logging
temperature, frame intervals, input latency and system power. Stop at 90 C.
Use preset 1 for the previous boot policy.

Readback derives from the controls. A custom combination or unavailable
governor reads -1. The GPU deadline selector also selects the wake behavior.
Hardware limits still apply. These are requested settings, not measured clocks.
The common CPU estimator and symmetric SCMI rate limits come from #554.
All presets share the S10 host rail policy from #555. Even profile 0 uses
these changes. Compare against the previous image to isolate their effect.

`kern.erhai_power.startup_rails` reports the S10 CX/MX host request. A value
of 1 means the helper returned success (including an already-low vote),
0 means skipped, and -1 means failure. It does not measure rail voltage.
Explicit boot overrides stay in effect. Switching presets never rewrites rails.
After flashing, run `sudo sh drivers/soc/thermal/tests/joint-profile.sh` on the
device. Check host votes, suspend/resume, DPU underruns and GPU recovery separately.
