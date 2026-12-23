<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# M2 Pro 私人实验构建

本分支在设备初始化时选用 Prime 动态 4、GPU 快速降档 1，保留 Deadline Boost 1 和降温滞回 0。调频策略不依赖 AIR。先核对 [Mac 源码构建环境](BUILD-MACOS-0.14.0.md)，使用本分支的 SDK、Docker 镜像和输入版本。仅在 M2 Pro 操作。

## 启用 QuartzCore AIR 预编译

另备与平板系统版本一致的只读系统卷根目录。脚本读取其 System/Library/CoreServices/SystemVersion.plist，核对 pins/kernel-build.lock.toml 的 desktop_collection.build（26C91），并读取 System/Library/Frameworks/QuartzCore.framework/Resources/default.metallib。M2 Pro 本机系统如为 27.2.1，不能使用 / 代替 26C91 的已挂载根目录。请按实际卷名调整路径。

```sh
export ERHAI_AIR_OS_ROOT="/Volumes/目标系统卷"
export ERHAI_BUILD_JOBS=2
export ERHAI_MACOS_SYSTEM_DISK=1
export OUT="$HOME/erhai-macos/out-a830"
export INPUTS="$HOME/erhai-macos/inputs"
mkdir -p "$OUT"
tools/build graphics --inputs "$INPUTS" --output "$OUT"
PLUGIN="$OUT/graphics/NativeAdrenoMetal.bundle"
codesign --verify --strict --verbose=2 "$PLUGIN"
find "$PLUGIN/Contents/Resources/air-cache" -name '*.nmir3' | wc -l
```

图形验证通过后，保留这些环境变量，使用相同输出目录和已有的个人安装参数运行 `tools/build bundle --from-source`。不使用发布预构建包。不要上传系统文件、编译产物、缓存或含个人数据的镜像。

- 容器内构建 Linux 宿主工具，复用项目 AIR 源码、固定 Mesa 和溢出修复补丁，执行 `--chip a830 --fs-desc-set-1`。保留默认 MSAA 和参数缓冲区行为。仅处理 QuartzCore，未提供额外函数常量清单。
- 工具可能跳过无法编译的函数。检查 JSON 中的 pass_fc0、fail 和 cache_stores。无有效条目、格式或芯片不匹配、校验失败会中止。签名前装入目录。系统框架不会复制进插件。
- 私有签名产物只按本地印记复用，印记覆盖图形源码、Mesa、镜像、系统构建号和库内容，复用前重算插件和两个辅助程序的内容与文件模式摘要。未播种的 NativeAdrenoMetal 二进制仍可复用。需要重建时换一个空输出目录。取消 `ERHAI_AIR_OS_ROOT` 后重新运行 graphics 会切回普通路径。确认新插件不含 air-cache，再组装普通镜像。
- 运行时验收用相同系统和图形负载、独立冷进程，避免已有用户缓存掩盖。给测试进程设置 `NATIVE_METAL_LOG_SEED_CACHE=1`，检查标准错误的 SeedCache hits 和系统日志 nmv2-air-cache 的 seed 增量。26C91 的 QuartzCore 库头可见 backdrop_capture_compute_tile_lph，可作为候选函数，须先确认离线编译成功且测试进程确实调用它。核对同一函数、特化参数和缓存键，比较无种子与有种子启动。未覆盖的特化应仍能即时编译。不删除日常缓存。产物数量不能证明命中或节能。

## 实机复核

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
