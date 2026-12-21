<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->

USB-C event tracking and the SM8750 DisplayPort driver: EDID/AUX/link-training/QMP PHY models, WCD9395-USBSS routing plan, DP controller and DPU external-path groundwork.

`Sm8750Dp` always publishes the read-only port state (`HPD`, `AltMode`, `LaneCount`, `Orientation`, `SBUPlanValid`) and writes no DP, QMP, clock or mux register.

- `sm8750-dp=1`: the worker runs D1, a read-only survey (`DpSurvey.h`: every block loaded only behind its own clock gate; loads only, no stores), and D2, decoded port-event logging.
- `sm8750-dp=2` (`sm8750-dp-train=1` by default): D3/D4. On a DP HPD event `DpAuxEngine` takes the shared combo-PHY route through `DpSm8750` (WCD9395-USBSS via `ErhaiPump`'s `erhai_usbss_set_dp_mode`, QMP DP PHY, DISPCC AUX/LINK clocks, MMCX vote), reads DPCD/EDID and trains the link (RBR/HBR/HBR2, source cap `kRateMaxMbps` in `DpHw.h`); on HPD loss or exit it stops mainlink/AUX and restores the USB route. Pin C/E 4-lane (DP only, USB 2 kept) is the supported live route; Pin D/F (USB3+DP) requires an already trained USB3 PHY and is refused otherwise. `sm8750-dp-train=0` or `sm8750-dp-live=0` disarm the write path.
- Other arguments: `sm8750-dp-survey=0` (no survey, no MMIO at all), `sm8750-dp-raw=N` (raw bytes of the first N notifications, default 16, max 1000), `sm8750-dp-delay=S` (wait S s before the survey, max 600).

This cut stops at D4: the DPU external scanout (INTF0/CTL1/LM4-5/DP DMA/SMMU slots) and the macOS second display head are not implemented yet, so no external picture is produced; D5-D9 follow.
