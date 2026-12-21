<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->

USB-C event tracking and SM8750 DisplayPort models for EDID, AUX, link training and QMP PHY. The WCD9390-USBSS model describes orientation and DP/USB routing with a read-only state comparison function.

`Sm8750Dp` always publishes the read-only port state (`HPD`, `AltMode`, `LaneCount`, `Orientation`, `SBUPlanValid`) and writes no DP, QMP, clock or mux register. `sm8750-dp=1` additionally starts a worker for D1, a read-only survey (`DpSurvey.h`: every block is loaded only behind its own clock gate; loads only, no stores), and D2, decoded port-event logging (changes and what a plug would program, logged only); `sm8750-dp=0` (default) keeps the previous behaviour exactly. Other arguments: `sm8750-dp-survey=0` (no survey, no MMIO at all), `sm8750-dp-raw=N` (raw bytes of the first N notifications, default 16, max 1000), `sm8750-dp-delay=S` (wait S s before the survey, max 600).

This cut contains D1/D2 only (read-only): the DP write path, AUX/EDID/link training, DPU external scanout and the macOS second display head are not implemented yet.
