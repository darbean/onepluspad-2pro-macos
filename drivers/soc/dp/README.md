<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->

USB-C 端口事件跟踪和 SM8750 DisplayPort 软件模型，包含 EDID、AUX、链路训练及 QMP PHY。WCD9390-USBSS 模型描述正反插及 DP/USB 路由，提供只读状态比对。

`Sm8750Dp` 始终发布只读端口状态（`HPD` / `AltMode` / `LaneCount` / `Orientation` / `SBUPlanValid`），不写任何 DP、QMP、时钟或复用器寄存器。`sm8750-dp=1` 额外启动工作线程：D1 只读探测（`DpSurvey.h`，各块都在自己的时钟门之后读取，全部是 load，无 store）和 D2 端口事件日志（解码后的变化与“若要插屏会怎么配”的记录，仅记录不写入）；`sm8750-dp=0`（默认）行为与之前完全一致。其他参数：`sm8750-dp-survey=0`（不做探测、完全不碰 MMIO）、`sm8750-dp-raw=N`（前 N 条通知的原始字节，默认 16，最大 1000）、`sm8750-dp-delay=S`（探测前等待 S 秒，最大 600）。

当前版本只包含 D1/D2（只读），尚未实现 DP 写入路径、AUX/EDID/链路训练、DPU 外接扫描和 macOS 第二显示头。
