<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 一加平板 2 Pro 个人实测记录与刷机后测试顺序

2026-12-23，macOS 27.3.1 (26C91)。刷机前运行 a275b79，源码对照点 de716de。CPU 实验在 b3e04de 引入。此次只记录现状，未生成或植入 AIR 预编译缓存。

## 刷机后先验证 CPU

1. 核对实际构建号和 `sysctl kern.erhai_cpu.mode kern.erhai_cpu.power_profile kern.erhai_cpu.cooling_hysteresis machdep.sm8750_gpu_fast_down machdep.sm8750_gpu_deadline_boost`。旧镜像预期为 2、0、0、0、1。69c7ce7 镜像预期为 2、4、0、1、1。模式 3 默认镜像预期为 2、4、0、1、3，联合策略读回为 3。复现以下 CPU 对照前将 power_profile 和 fast_down 都设为 0，结束恢复测试前读值。若不一致，先查原因。记录原值，所有试验结束或中断时还原并读回。
2. 固定电池供电、亮度、刷新率、浏览器窗口及后台应用。首次启动单列，等后台活动与温度稳定后再测。保持 GPU 策略不变，降温滞回关闭，不清缓存，不以制造高温来验证保护。
3. 原始 0 与影子 3 先对照，再交错测试均衡 1、节能 2、动态 4 与原始 0。各场景尽量重复三轮。每次切换等统计更新，按模式和代次取差值。详见 [PrimeProfiles](../drivers/soc/thermal/PrimeProfiles.md)。
4. Chrome 静置、[首页](https://www.bilibili.com/?spm_id_from=333.788.0.0)往返、连续下拉加载新内容、停止后回落、[固定视频](https://www.bilibili.com/video/BV1TmUpzJEQC/)窗口播放分别计量。记录实际滚动速度、输入方式、编码、清晰度、弹幕和掉帧。自动滚动与实体触控板分组。
5. 同步记录整机平均功率和能耗、CPU 请求与实际档位驻留、温度、温控上限、SCMI 状态、输入加速计数、WindowServer 与 Chrome CPU、GPU 驻留和恢复计数。记录停止后首秒及后续降频。影子建议次数不能代替硬件驻留。性能或温度异常时停止并恢复。

刷机前一次自动滚动观测为往返 15.40 W、下拉 17.43 W。往返 28 个样本中 25 个请求 4.32 GHz，下拉 14 个样本均请求 4.32 GHz，实测均值约 3.22 GHz。短窗口且存在温度差异，刷机后需重测模式 0，不能直接据此计算收益。

## AIR 缓存留待 CPU 对照完成后处理

当前用户 NativeAdrenoMetalV2-air-cache 目录包含 1299 个 .nmir3 文件，约 7.9 MiB。系统共享目录 /Library/GPUBundles/NativeAdrenoMetal.cache/air-v3 不存在。/System/Library/Extensions/NativeAdrenoMetal.bundle/Contents/Resources 仅有 gpu-build.json，未见 air-cache 或 air-cache.nmpack。已安装二进制含对应读取入口。

| 日志快照 | 查询 | 可写命中 | 系统 | 包 | 预置目录 | 冷未命中 |
|---|---:|---:|---:|---:|---:|---:|
| A | 960 | 728 | 0 | 0 | 0 | 232 |
| B | 960 | 956 | 0 | 0 | 0 | 4 |

两小时内的 nmv2-air-cache 累计快照，未关联进程。不可相加或视为同一应用的冷暖对照。未命中不代表都能预编译。对刷机后首次渲染和启动峰值可能有帮助，持续滚动和常驻内存收益未知。

- [UniXNU 构建参考](https://github.com/UniXNU/UniXNU/blob/6a8a3639b16b2bae452034e3701b03d8d9a4b111/scripts/build-native-metal-plugin.py) 的 ensure_desktop_seed_air_cache_tar 从匹配系统框架提取并去重 metallib。对照 NativeMetal 7b8620c。不能直接复用 A740 输出。
- 本项目 userland/nativemetal 下的 nm_air_precompile.cpp 支持 --chip a830，默认 A740。核对 --fs-desc-set-1、MSAA、编译器版本、Mesa 补丁、A830 屏障预算和特化参数。air_cache.cpp 计算缓存键。NativeAdrenoMetalV2.mm 按可写、预置包、系统、预置目录顺序查询。
- 主要工作为远端宿主机工具构建、跨平台缓存一致性和系统镜像输入。先用小批系统框架验证命中，再考虑 tools/build 的构建缓存键、graphics.py 和 prepare-bundle.py 签名前资源放置。先试可选目录，保留即时编译回退，单文件包后评估。禁止将系统框架或派生缓存提交进仓库。
