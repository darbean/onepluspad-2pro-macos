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
