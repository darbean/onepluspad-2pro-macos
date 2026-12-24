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
Two consecutive maximum samples request one step down unless the estimated
work needs the top level. This is sampled evidence, not exact residency.
The personal ab5d574 trial logged 102.7 C with a 4089600 kHz cap. Of 19
samples at or above 95 C in the list window, 16 reached the cap. Trial
bands below are relative to the full SCMI table, never stacked on board limits.

| TSENS1 peak | Excluded levels | Trial ceiling on this tablet |
| --- | ---: | ---: |
| 90 to below 95 C | 2 | 4089600 kHz |
| 95 to below 100 C | 4 | 3513600 kHz |
| 100 C and above | 5 | 3283200 kHz |

cpu1-compute-khz uses the busiest estimated work with governor headroom,
before saturation jumps, input boosts, interactive floors and caps. Above
the proposed ceiling, defer new restrictions for the first 200 ms from
90 C (two nominal polls). At 100 C skip grace. Existing restrictions stay.
Missing readings never grant a compute exception or release held steps.
Only a valid reading at or below 82 C rearms grace within the preset.
Release one level per cool second. Gaps over 250 ms restart cool timing
and top sampling, preserving hot history. A poll outside preset 3 clears it.
Inspect cpu1-feedback-steps, cpu1-ceiling-khz and cpu1-current-khz.
Thermal pressure tracks board trips. Board and manual caps take priority.
Compare against ab5d574 with fixed battery, brightness and foreground load.
Stop workload at 90 C. Exercise hotter branches with synthetic tests.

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

## Sustained CPU load and board temperature (personal preset 3)

Each cluster independently counts consecutive governor polls with busiest
core wall utilization or pre-jump compute demand at least 90% of maximum.
Three observations span about 200 ms. A low sample clears the count.
Input and interactive floors alone never qualify. No new frequency floor
or hold timer is added. When demand drops below a newly imposed ceiling
the governor requests the lower level directly. SCMI rate limiting still
applies. A recent write may defer the change until the next eligible
scheduler event or poll. Only board and explicit hard caps bypass it.

| PM8550 skin NTC | Perf upper bound | Prime upper bound | Release |
| --- | ---: | ---: | --- |
| 60 C | 2918400 kHz | 3283200 kHz | 57 C |
| 65 C | 2745600 kHz | 3072000 kHz | 62 C |

These are experimental bounds for this device, rounded down to an available
OPP and intersected with existing caps. The 60 C observation point comes
from ErhaiThermalBoard.h, channel 0x144. It is neither a safety limit nor
a measured surface temperature. On ab5d574 the second Geekbench run reached
66.8 C on this sensor. During paired maximum requests the Clang and Ray
Tracer samples averaged 2.61–2.71 GHz Perf and 3.00–3.03 GHz Prime. The
upper band rounds these up. The lower band allows one more level. The
3 C release margin is a trial to avoid toggling around the two bands.

Read cpu{0,1}-high-load-polls (0–3), cpu{0,1}-skin-cap-khz (0 means no
skin cap), target, current and ceiling with skin-mC. Once engaged, caps
survive load gaps until cool. Missing or older than 1500 ms readings
cannot change the band. A persistent sensor loss holds the last cap until
a valid reading or a poll outside preset 3. Board trips remain independent.
Compare matched runs with ca3c4bf at equal starting temperatures and power
source. Record throughput, time above each band and post-load frequency.
No performance gain has been established.

## Prime transition attribution

On the new image save the table with `ioreg -rc Sm8750Thermal -d1 > prime.txt`.
Start with `sudo sysctl machdep.erhai_trace_prime_on=1`. Stop after a short
sample with `sudo sysctl machdep.erhai_trace_prime_on=0` even if interrupted.
Save `sysctl -b machdep.erhai_trace_prime > prime.bin`, then run
`python3 tests/prime-trace.py prime.bin prime.txt > prime.csv` from this directory.

The 32768-slot ETR1 ring records successful changed Prime fast-channel
requests in governor mode, not actual hardware residency. Input events
have no compute sample. Work CPU is the core contributing the largest
work estimate. Wall CPU supplies the busiest wall-time estimate. Both
can differ from the CPU invoking the callback. No PID attribution.
Compute means the estimated work exceeded the preceding OPP below the new
target. For jump-review compare the next transitions with frame times.
A short jump may serve latency. Floor flags indicate activity only. Do not
attribute a transition to a process solely from concurrent CPU usage.

## Optional board probes and demand feedback

Both runtime switches default to zero at boot. Read the current preset before
testing. Allow one thermal poll for a policy change and at least six seconds
for an entire ADC rotation. Use the last line to disable both experiments.

```sh
sysctl kern.erhai_power.profile kern.erhai_power.extra_sensors kern.erhai_power.adaptive_joint
sudo sysctl kern.erhai_power.extra_sensors=1
ioreg -r -c Sm8750Thermal -l | grep -E 'gpio2|subboard|svooc-mos|8550-die|adaptive-joint'
sudo sysctl kern.erhai_power.adaptive_joint=1
sudo sysctl kern.erhai_power.adaptive_joint=0 kern.erhai_power.extra_sensors=0
```

The five probes run one at a time after the existing charging checks, one
per second. Inspect status, raw code, monotonic stamp-ms and signed 32-bit
mC. A failed channel stays disabled until reboot. A shared ADC fault stops
all conversions under the existing driver rule. Disabling clears probe
properties. Modes 0 and 1 ignore these diagnostic channels for control. Mode 2 uses them only to restrict headroom.
The MOS channel assumes the stock pin configuration and the same 100 kΩ
NTC curve as the connectors. Confirm this against Android before calibration.

The policy requires preset 3 with Low Power Mode off. The IORegistry
adaptive-joint-flags value is 0 when inactive, 1 for demand release and
3 when sustained Prime work also qualifies for extra headroom. Three
100 ms polls at or above 80% wall utilization, fresh Skin below 57 C,
Prime at or below 82 C and no active board or cluster restriction qualify.
The scheduler checks current and smoothed demand before using the 80%
target. Below 25% with no interaction floor it uses 92%. Existing thermal,
power and user ceilings still apply. Domain 0 keeps its existing governor.

Two consecutive eligible GPU downshift windows at or below 15% busy can
drop one level if both are outside boost intervals. Existing demand margin,
deadline handling and idle rules remain. Compare with the same brightness,
power source and initial temperature. Record idle power, scroll frame gaps,
video frequency residency and repeated compute scores with probes held
constant. Restore the original preset if changed.

## Fused mode 2

With preset 3 selected, request the experiment with
`sudo sysctl kern.erhai_power.adaptive_joint=2`. This automatically runs
the five probes. Independent `extra_sensors=1` keeps them running in
modes 0 and 1 for matched comparisons. Use 1 to return to demand feedback,
or 0 to restore the original preset. Low Power Mode or leaving preset 3
suspends the experiment. Read the effective state after a full rotation.

```sh
ioreg -r -c Sm8750Thermal -l | grep -E 'joint-|8550-die|gpio2|subboard|svooc-mos'
```

`joint-effective-mode` reports the actual mode. During warmup or loss
of any input, mode 2 falls back to 1, clears the budget and retries as
data becomes available. A probe conversion fault can require a reboot.
`joint-invalid-mask` bits 0–9 correspond to GPIO2, subboard, MOS, PMK die,
PM die, Skin, XO, pack, USB and battery connector. Bit 10 means unavailable
ADC, chip telemetry, OPP tables or GPU service. Bit 11 means no valid GPU
counter interval. Probe readings expire after 7 s, pack after 10 s, and
other board readings after 1.8 s. Pack age uses the original gauge reply.

`joint-budget` contains CPU peak core and GPU busy permille, pressure,
CPU and GPU ceiling steps below maximum, board, rail and battery offsets,
trend and cumulative GPU deadline miss observations. Interpret offsets as
signed 32-bit mC. A positive offset means the trial reference was exceeded.
The three regions estimate thermal pressure, not physical case temperatures.
The board average gives Skin half the weight, with separate hot spot limits.
Rail and battery use the hottest offset in each group. See JointBudget.h
for experimental reference values. They are uncalibrated on this device.

Every five seconds the increase of the largest offset adds up to 2 C of
forecast margin. Pressure enters at 0 and +5 C, with 2 C release hysteresis
and one step per second. Three consecutive CPU (80%) or GPU (70%) busy
polls enable a ceiling adjustment. A sole busy processor keeps one more
OPP than its peer. Mixed loads share the reduction unless a pending fence
missed its deadline, which favors the GPU. Once neither side qualifies,
the extra ceilings clear on the next poll. This is frequency allocation,
without a wattage model. Existing thermal limits retain precedence.

With at most 25% GPU busy in a fresh completed window and more than half
the lead interval left, speculative deadline acceleration rises by at most
one OPP above policy. A proven miss keeps the ordinary response. Check
frequency residency, frame intervals and power on hardware before deciding
whether to change the default.
