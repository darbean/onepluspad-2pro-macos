<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->

USB-C 端口事件跟踪和 SM8750 DisplayPort 驱动：EDID/AUX/链路训练/QMP PHY 模型、WCD9395-USBSS 路由计划、DP 控制器与 DPU 外接路径的基础代码。

`Sm8750Dp` 始终发布只读端口状态（`HPD` / `AltMode` / `LaneCount` / `Orientation` / `SBUPlanValid`），不写任何 DP、QMP、时钟或复用器寄存器。

- `sm8750-dp=1`：工作线程运行 D1 只读探测（`DpSurvey.h`，各块都在自己的时钟门之后读取，全部是 load，无 store）和 D2 端口事件日志（解码后的变化与计划，仅记录不写入）。
- `sm8750-dp=2`（默认 `sm8750-dp-train=1`）：D3/D4。收到 DP HPD 事件后，`DpAuxEngine` 通过 `DpSm8750` 取得共享 combo-PHY 路由（`ErhaiPump` 的 `erhai_usbss_set_dp_mode` 切 WCD9395-USBSS、QMP DP PHY、DISPCC AUX/LINK 时钟、MMCX 投票），读取 DPCD/EDID 并做链路训练（RBR/HBR/HBR2，源端上限按 `DpHw.h` 的 `kRateMaxMbps`）；HPD 丢失/退出时停 mainlink/AUX 并把 USB 路由恢复。首版支持 Pin C/E 4-lane（DP-only，USB2 保留）；Pin D/F（USB3+DP）要求已有 USB3 PHY，否则拒绝。`sm8750-dp-train=0` 或 `sm8750-dp-live=0` 可关闭写入路径。
- 其他参数：`sm8750-dp-survey=0`（不做探测、完全不碰 MMIO）、`sm8750-dp-raw=N`（前 N 条通知原始字节，默认 16，最大 1000）、`sm8750-dp-delay=S`（探测前等待 S 秒，最大 600）。

当前版本到 D4 为止：不启动 DPU 外接扫描（INTF0/CTL1/LM4-5/DP DMA/SMMU 槽）也没有 macOS 第二显示头，因此还没有外屏画面输出；D5–D9 后续接。
