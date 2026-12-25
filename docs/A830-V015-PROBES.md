<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 0.15.0 五路温度采集

默认关闭。读数仅供诊断，不改变调频和充电策略。与原有温度通道共用 ADC。
在每秒一次的 XO、机身和充电连接器采样之后轮询一路。启用前记录原值，验证后恢复。

```sh
(
  set -e
  key=kern.erhai_power.extra_sensors
  original=$(sysctl -n "$key")
  trap 'sudo sysctl -w "$key=$original"' EXIT
  sudo sysctl -w "$key=1"
  for pass in 1 2; do
    sleep 7
    ioreg -rc Sm8750Thermal -d1 | grep -E 'gpio2-|subboard-|svooc-mos-|pmk?8550-die-|skin-mC|xo-mC'
  done
)
```

两次检查均应见五路 status 为 ok，stamp-ms 为递增的单调时间，code 为原始码，mC 按有符号 32 位毫摄氏度解释。
两路 PMIC 使用 15 微秒等待，对应寄存器索引 0。MOS 热敏电阻曲线仍需与安卓实测校准。
单路转换失败后该路本次启动不再重试。共享 ADC 停止时应停止测试并检查原有通道，必要时重启。
关闭后下一次热轮询清理五路属性。检查原有机身、XO 和充电保护状态。

## TurnipMetal 调频实验

新版 kern.erhai_power.profile 的编号不同于 0.14.1。启动值为 0。通过
`sudo sysctl -w kern.erhai_power.profile=3` 选择组合，结束恢复此前值。
固定频率、调度回调不可用或低电量模式下暂停实验。约 100 ms 后检查实际状态。

| 请求 | Prime | GPU | 温度预算 |
| --- | --- | --- | --- |
| 0 | 原生 | 原生 | 关闭 |
| 1 | 动态 | 原生 | 关闭 |
| 2 | 原生 | 动态 | 关闭 |
| 3 | 动态 | 动态 | 关闭 |
| 4 | 动态 | 动态 | 十路输入，自动开启五路探头 |

Prime 根据 8 和 64 ms 负载滤波选择目标利用率 80%、88% 或 92%，跳至最高频的阈值依次为 90%、95%、98%。
动态 Prime 的 8 ms 滤波值低于 90% 时，计算请求最多为最高频的 90%，实际向上取整到可用档位。
空闲核读取负载时半衰期缩短到 16 ms。保留 CPU 输入下限、限速和热上限。小核策略不变。
动态 GPU 不再因单独触控预唤醒或续期 300 ms，提交、亮屏与显式提升路径保留。
连续两个窗口忙碌率低于 45%、帧需求不高于当前频率且没有连续迟帧信号时，
只保留最近两个窗口的工作量与帧请求。新帧仍按周期、耗时和估算周期数独立请求频率。

模式 4 分别预测板温、供电和电池组的温度裕量变化，每五秒更新，各组最多预加 2°C 后取最大值。
仅 CPU 持续忙时，零散迟帧不会夺走 CPU 的预算。两边都持续忙时，只有在当前上限内
有机会靠提频赶上原始期限的迟帧才能为 GPU 少降一档。原始迟帧计数口径不变。
预算只调上限，不给任一侧发升频请求。

```sh
sysctl kern.erhai_power.profile kern.erhai_power.extra_sensors kern.erhai_cpu.mode
ioreg -rc Sm8750Thermal -d1 | grep -E 'joint-|cpu1-(current|target|cap)|gpu-ceiling'
sysctl machdep.sm8750_gpu_busy machdep.sm8750_gpu_recovery
```

joint-effective-mode 是有效模式。模式 4 请求后等待至少两轮轮询，缺失或过期时回退到 3。
joint-invalid-mask 位 0 至 9 分别对应 GPIO2、副板、MOS、PMK、PM、机身、XO、电池、USB、电池连接器。
位 10 表示 ADC 或 GPU 档位表不可用。预算只在连续三次采样存在高负载且有温度压力时收紧档位，
不会提高原有温控上限。压力采用实验参考值，MOS 和两路 PMIC 仍待校准，先验证读数再测模式 4。

模式 4 用 Prime 最忙核利用率 ≥80%、GPU 实测忙碌时间占比 ≥70% 分别累计连续三轮。
GPU 每轮用同一组有效窗口的总忙碌时长除以总测量时长。覆盖不足轮询间隔的 70%、
间隔超过 350 ms 或刚进入模式时 GPU 不累计。joint-gpu-duty-permille 报告判定值，
无有效区间时为零。该值只代表已测窗口，例如一轮 100 ms 中测到 70 ms、忙 49 ms，
报告 700，无法据此推断未测时段的活动。三轮判定只用于分配热预算，调频器可即时响应实际工作。
Prime 切入动态模式时快滤波从零开始，不以首个样本直接确认满载。
实际对照分别跑 CPU 与 GPU 测试，固定供电、初始温度、亮度与刷新率，交错比较 0/1、0/2、
3/4，每组至少五次，记录分数、能耗、频率驻留、温升和结束后的回落时间，报告中位数和范围。

joint-stats 前七项为 Prime 最忙核千分比、轮询间 GPU 窗口忙碌峰值千分比、期间迟帧计数、
累计低负载窗口数、压力级别、Prime 和 GPU 降档步数。末五项为 Prime 请求累计分类
（一般、达到最大需求、交互下限、输入下限、被上限约束）。累计值按区间取差，
表示需求计算次数，实际驻留另查 cpu1-residency-ms。模式 1 不采 GPU 反馈，模式 2 不累计 Prime 分类。

先以相同窗口、亮度和供电交错测试 0、1、2、3、0，确认模式 4 的十路状态后再测 3、4、3。
同步记录显示更新、温度、GPU 忙碌率和驻留，禁止用浏览器回调率代替上屏率。
