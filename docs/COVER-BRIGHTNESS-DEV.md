# 0.14.0 键盘盖亮度实验

个人开发分支。六次吸附后约 102–105 ms 观测到系统亮度减事件。计时起点与驱动首次同步不一定相同。有线包来源仍待实测。不要将本分支作为发布版本。

## 候选修复开关

下方命令开启拦截实验。对照版改成 erhai-brightness-guard=0。省略开关或未启用 trace 都不会拦截。guard=1 表示已启用，blocked=1 表示本轮已丢弃一帧。仅对首次同步后不足 150 ms 内、在线的首个有效有线媒体帧生效，且须单独包含一个 0x70、开盖、没有已按下的普通键或媒体键。150 ms 是实验值。后续重复帧和松键正常处理。首帧为空会耗用本轮机会。若吸上立即真实按下亮度减，也可能丢掉这次按下，直到再次上报或重新按键。若真实按键受影响请停用。

## 构建机

先运行 tests/host-tests.toml 的 keyboard-layout 测试。以下命令沿用 BUILD-MACOS-0.14.0.md 中的布局示例，须与设备实际布局、系统版本、recipe 和构建输入一致。使用独立输出目录，按原教程备齐匹配的内核和桌面构建依赖。普通 bundle 不接受 --boot-arg。只在测试机临时启动，开发模式包含额外调试工具，核对最终启动参数并保持 USB shell、USB HID、触摸和键盘模拟关闭。

```sh
ROOT="$HOME/erhai-macos"
OUT="$ROOT/build-v014-cover"
INPUTS="$ROOT/inputs"
python tools/build kernel --inputs "$INPUTS" --output "$OUT"
python tools/build desktop --inputs "$INPUTS" --output "$OUT" --esp --persistent-data \
  --reset-after 0 --layout android-macos --android-gib 128 --recipe "$ROOT/account.toml" \
  --development --boot-arg erhai-s1poe=1 --boot-arg erhai-keyboard-trace=1 --boot-arg erhai-brightness-guard=1 \
  --boot-arg sm8750-usb-shell=0 --boot-arg sm8750-usb-hid=0 \
  --boot-arg erhai-touch-inject=0 --boot-arg erhai-keyboard-sim=0
python tools/build stage0 --inputs "$INPUTS" --output "$OUT"
python tools/boot-hook.py --no-android --stage0 "$OUT/stage0.bin" \
  --uefi "$OUT/boot-esp-persistent.img" --bundle "$OUT/BOOT.BIN" \
  --boot-manager "$OUT/UniXNU.efi" -o "$OUT/ram.img"
```

参考 BUILD.md 的临时启动章节。确认 ram.img 不超过 240 MiB、已有备份且可恢复，使用另一台电脑 fastboot boot 临时启动。不要 flash。临时启动仍会使用已安装的数据卷。

## 对照

取下键盘盖 5 秒，握持两侧吸上，等 3 秒后读取。重复两次，再做一轮吸上立即真实轻按亮度减，最后在稳定连接后检查轻按、长按、释放及 Fn。若两类信号相同，无法凭该规则可靠区分。不要公开完整 IORegistry。

```sh
ioreg -r -c ErhaiKeyboard -d 1 | grep CoverBrightnessTrace
```

确认 cycle 更新、sync 非零、failures 为零。属性缺失时没有观测结果。keys/media 统计上电到首次同步后 1 秒内的有效有线报文。rawDown/rawUp 是双槽任一 0x70 出现和消失。hidDown/hidUp 是成功交付的报告 6 对应变化。时间为原始接收时的系统启动后毫秒，零表示未观察到。晚到的释放也会记录。

candidate 单独观察首次同步后在线的首个有效媒体报告及紧接的下一份媒体报告。elapsed 是首帧距同步的毫秒数。0 未收到，1 首帧为空或不是单独的亮度减，2 单独亮度减仍在等下一帧，3 下一帧为空，4 下一帧非空。缺失不算释放。候选命中不能证明误触。需结合原始与交付事件、肉眼亮度和真实轻按对照。

## 同次启动检查 S1POE

上面的命令已加入 `--boot-arg erhai-s1poe=1`。需要此分支重新生成内核与启动镜像，不能复用旧内核。首次尝试只用临时启动。早期 EL1 读取尚未在目标固件上实测，若启动异常，复位回原系统，去掉该参数重新打包即可单测键盘。默认不读寄存器。

```sh
sysctl -n hw.ncpu
sysctl -n machdep.cpu.erhai_s1poe
```

本机预期 8 位，从左至右是逻辑 CPU 0 到 7。各位对应 ID_AA64MMFR3_EL1 的 S1POE 字段（第 19 至 16 位）。只读缓存，不输出完整寄存器。

| 示例 | 解读 |
|---|---|
| `11111111` | 八核均报告支持标准权限覆盖，仍需另行评估系统库与线程切换 |
| `00000000` | 八核均未向当前内核报告支持 |
| `--------` | 未采样，先核对启动参数 |
| `1111-110` | CPU 4 缺样，CPU 7 报告 0，不能按全核支持处理 |

其他十六进制值保留原样，须对照对应架构版本。unknown oid 表示节点不可用，先确认内核版本。请记录上述两行输出，不用提交完整日志。该诊断没有开启 JIT、改变权限或修复绿联播放器。
