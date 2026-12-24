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
短突发和持续饱和恢复原生余量，负载下降时提高目标利用率，原生输入下限、限速和热上限保留。
GPU 连续两个忙碌率低于 45% 且没有新帧请求的窗口，在无迟帧信号时清除过时的工作量请求。
保留最近两个工作量请求及原生帧预测、触控提升和空闲唤醒策略。

```sh
sysctl kern.erhai_power.profile kern.erhai_power.extra_sensors kern.erhai_cpu.mode
ioreg -rc Sm8750Thermal -d1 | grep -E 'joint-|cpu1-(current|target|cap)|gpu-ceiling'
sysctl machdep.sm8750_gpu_busy machdep.sm8750_gpu_recovery
```

joint-effective-mode 是有效模式。模式 4 请求后等待至少两轮轮询，缺失或过期时回退到 3。
joint-invalid-mask 位 0 至 9 分别对应 GPIO2、副板、MOS、PMK、PM、机身、XO、电池、USB、电池连接器。
位 10 表示 ADC 或 GPU 档位表不可用。预算只在连续三次采样存在高负载且有温度压力时收紧档位，
不会提高原有温控上限。压力采用实验参考值，MOS 和两路 PMIC 仍待校准，先验证读数再测模式 4。

joint-stats 前七项为 Prime 最忙核千分比、轮询间 GPU 窗口忙碌峰值千分比、期间迟帧计数、
累计低负载窗口数、压力级别、Prime 和 GPU 降档步数。末五项为 Prime 请求累计分类
（一般、达到最大需求、交互下限、输入下限、被上限约束）。累计值按区间取差，
表示需求计算次数，实际驻留另查 cpu1-residency-ms。模式 1 不采 GPU 反馈，模式 2 不累计 Prime 分类。

先以相同窗口、亮度和供电交错测试 0、1、2、3、0，确认模式 4 的十路状态后再测 3、4、3。
同步记录显示更新、温度、GPU 忙碌率和驻留，禁止用浏览器回调率代替上屏率。
