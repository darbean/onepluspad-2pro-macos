<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# M2 Pro 私人实验构建

本分支在设备初始化时选用 Prime 动态 4、GPU 快速降档 1，保留 Deadline Boost 1 和降温滞回 0。调频策略不依赖 AIR。先核对 [Mac 源码构建环境](BUILD-MACOS-0.14.0.md)，使用本分支的 SDK、Docker 镜像和输入版本。仅在 M2 Pro 操作。

## 在 M2 Pro 验证 AIR 单文件包

远端 564ac03 在 arm64 macOS 源码构建中自动读取锁定的系统镜像。无需设置 ERHAI_AIR_OS_ROOT。可复用输出目录。每次复用前会读取完整系统镜像或选中的 metallib 并校验缓存包摘要，首次升级会重建旧格式缓存。生成失败时图形构建可继续，但不会选取残留包。以下命令仅在 M2 Pro 运行，按实际位置设置 INPUTS。

```sh
set -eu
export ERHAI_BUILD_JOBS=2 ERHAI_MACOS_SYSTEM_DISK=1
export INPUTS="$HOME/erhai-macos/inputs"
export OUT="$(mktemp -d "$HOME/erhai-macos/out-a830.XXXXXX")"
tools/build graphics --inputs "$INPUTS" --output "$OUT"
PLUGIN="$OUT/graphics/NativeAdrenoMetal.bundle"
codesign --verify --strict --verbose=2 "$PLUGIN"
PACK="$PLUGIN/Contents/Resources/air-cache.nmpack"
test -s "$PACK"
cmp "$OUT/air-cache/air-cache.nmpack" "$PACK"
shasum -a 256 "$PACK"
cat "$OUT/air-cache/report.json" "$PLUGIN/Contents/Resources/gpu-build.json"
```

核对实际摘要与 pack_sha256、air_cache_sha256 一致，检查 pack_entries、fail、timeouts、errors。确认后沿用同一输出目录和个人安装参数运行 tools/build bundle --from-source，并再次核对最终插件。当前已刷入样本有 4899 条，仅作对照。命中率需用独立进程复测。

## 实机复核

以下首次启动预期适用于包含本地调频提交 acb404a 的新镜像。当前刷入版本启动后仍为 0 / 0。

启动、睡眠唤醒、临时回退后分别读取以下项目。首次启动应为 2、4、0、1、1，回退应为 2、0、0、0、1。核对 cpu1-profile-stats 模式与代次。

```sh
sysctl kern.erhai_cpu.mode kern.erhai_cpu.power_profile kern.erhai_cpu.cooling_hysteresis machdep.sm8750_gpu_fast_down machdep.sm8750_gpu_deadline_boost
ioreg -rc Sm8750Thermal -d1 | grep cpu1-profile-stats
# 仅需临时回退时执行
sudo sysctl kern.erhai_cpu.power_profile=0 machdep.sm8750_gpu_fast_down=0
```

## 刷机前的 Deadline Boost 观测

现有 Chrome 番剧视频 ep2365662 由 00:09 播至 02:49，未刷新。固定 4/1，按开、关、关、开顺序采集。每次追踪前约 9 秒用电池电压、电流积分，随后约 4 秒采 GPU 和显示环。Shown 表示驱动显示事件，不能代替解码掉帧计数。视频内容随时间变化。

|Deadline Boost|功率 W|GPU 顶档投票 %|GPU 忙时 %|触发次数|Shown 间隔 P95 ms|
|---|---:|---:|---:|---:|---:|
|开|7.36|0.56|31.08|3|66.77|
|关|9.27|0.00|30.61|0|66.68|
|关|8.61|0.00|31.06|0|66.68|
|开|8.48|2.21|31.11|3|66.68|

番剧列表无输入时 Prime 连续读到 103.1°C、103.5°C。降温后短暂切回列表约 2.9 秒，保护脚本提前结束。该轮 29 次触发中 28 次目标 1100 MHz，所有相邻触发间隔均超过 50 ms。29 次到期中 27 次下一目标仍为 1100 MHz。应区分基础负载、迟帧加速与其他下限，不能断言连续续期造成顶档。未完成列表关闭组及滚动对照。没有据此调整 3 ms 提前量、50 ms 保持时间或叠加行为。
