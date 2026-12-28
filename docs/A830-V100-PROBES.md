<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 一加平板 2 Pro 正式版 1.0.0 实验分支

本分支从 `v1.0.0`（`4c19514f`）开始。保留正式版的硬件队列分工、硬件光标、热压力上报、Mesa 和 TurnipMetal 版本锁。未移植旧 AIR 预编译缓存、重复的 IR3 补丁、强制关闭压缩或应用白名单。

## 调频和温控

`kern.erhai_power.profile` 是联合策略的请求值，开机默认 **3**。底层 `kern.erhai_cpu.mode` 仍为 2。调度需求或快速切换不可用、底层模式不是 2、或 macOS 进入低电量模式时，联合策略停用。以 Sm8750Thermal 的 `joint-effective-mode` 为准。

|profile|作用|
|---|---|
|0|正式版调频路径，供同固件对照|
|1|CPU 自适应请求|
|2|GPU 自适应请求|
|3|CPU、GPU 独立响应需求，结合桌面与应用队列反馈、显示期限及联合温控|
|4|在 3 上启用预测分配。根据板温、供电通路和电池各组相对阈值的变化，分别收紧两簇 CPU 与 GPU 的频点上限|

桌面队列为环 0，应用队列为环 1 至 3。队列反馈只计算已上环且带命令的有效任务，不含仍在软件中等待的任务。CPU 观察各簇负载，GPU 观察 GMU 忙碌窗口、队列进度和显示反馈。没有应用名称或跑分识别逻辑。充电状态来自电池电流采样，不能仅凭 AC 标志判断。

模式 3、4 自动按秒轮询五路附加 ADC，每秒读一路。其他模式可单独设 `kern.erhai_power.extra_sensors=1` 观测。每路提供 status、mC 和 stamp-ms，通道名依次为 gpio2、subboard、svooc-mos、pmk8550-die、pm8550-die。模式 3、4 下 `joint-invalid-mask` 的低五位同序，随后是 Skin、XO、电池包、USB 连接器、电池连接器。位 10 表示 ADC 或 GPU 档位表不可用。附加通道超过 7 秒、电池包超过 10 秒、其余通道超过 1.8 秒即过期。

模式 4 需要所有输入有效，预热或缺测时回退模式 3，清空预测状态。每组用 5 秒基线估算上升趋势，最多外推 2°C，每秒最多调整一级压力。模式 3、4 都以有效通道独立兜底。原有热限制始终优先。预测分配基于热余量和负载，不直接计量瓦数。阈值沿用实验分支 `e6eb4893` 的 JointBudget.h，需重新实测。

## 追踪与关联

GPU 和显示追踪开机关闭。管理员临时开启 `machdep.erhai_trace_gpu_on` 与 `machdep.erhai_trace_display_on` 后，另需打开 org.erhai.metal 的 frame 类别 debug 日志，才能采集 WindowServer 内部耗时。两环停止后，使用同一次开机、同一段采集的原始二进制文件。

```sh
python3 -B tools/a830_queue_report.py sample.gpu
python3 -B tools/a830_queue_report.py sample.gpu --display sample.disp
```

- 事件 1、2 保留正式版布局。事件 13、14、15 分别给出队列标识、时间线值和进程或桌面依赖等待。事件 9 在打开追踪时也采集模式 0 的桌面与应用队列深度，不触发升频。CPU 各簇的 cpu0-switch-causes、cpu1-switch-causes 先列升档再列降档，各有 Load、Saturated、Interactive、Input、Ceiling、Prediction、Sustained 七项，模式 0 每秒发布一次。驱动请求不等于硬件逐周期频率。各个统计量在轮询中分别读取，窗口边界可能略有差异。
- 事件 32 将作业临时编号关联到围栏，33 在桌面任务排队时记录只读输入表面及此前最后一次声明写入的 GPU 作业。编号仅在设备生命周期内有意义。显示事件 18 是驱动确认围栏的时间，21 是显示更新。CSV 以主机绝对时钟 tick 为单位。每个输入一行，同一显示帧可能重复。缺失、重复或无效的来源留空。GPU 合批退休可能没有精确退休时间。
- 仅凭同一桌面任务的输入列表不能确定某个输入属于哪扇窗口。CPU 绘制、未上报的写入、已被环形缓冲覆盖的事件和未实际采样的绑定都限制归因。不能把空白字段解释为纯白内容或应用没有绘制。
- ErhaiFrame 通过进程、q、last 及批内 index 关联记录。多批或多录制共享末次提交需单独处理。约八分之一的命令缓冲进入阶段采样。ErhaiStage、ErhaiPhase、ErhaiDraw、ErhaiBlend 分别描述渲染阶段、循环与分块、绘制类型及混合组。arm 4 在可细分的纹理混合组中随机抽一组，依据重复纹理形状选择内部切点。ErhaiDepth 区分次级命令录制时的深度测试、写入及 LRZ 状态和主命令最终的失效原因。时间戳本身会改变流水线，需比较关闭追踪、仅帧和细分各组开销。
- 验证时分别检查主全屏段距 5 ms 的差值和端到端延迟。144 Hz 的刷新间隔约 6.94 ms。两个指标不可相互替代。

## 构建与键盘

在远程构建机使用本分支的标准 tools/build。默认取锁定的 TurnipMetal `ccfdb606`，自动应用 drivers/soc/gpu/turnipmetal 下的 queues.patch 与 desktop.patch。两者都计入构建缓存键。后者在原有 Mesa 序列末尾添加 0057。主机测试使用同样的补丁。显式指定 `--turnipmetal` 时须在该副本预先应用这两份补丁，构建不会改写指定目录。

虚拟键盘使用实验分支 `36aae4fa` 的 ErhaiVKeyboard 与 HID 桥，包含登录、锁屏和桌面启动项，停用 org.erhai.osk 启动项。保留正式版实体键盘驱动。新建数据卷时默认关闭登录窗口的系统辅助功能键盘。保留数据升级不会重写已有的辅助功能设置，若出现两套键盘，请检查系统设置中的辅助功能键盘和锁定屏幕的辅助功能选项。重刷后需验证拆下键盘盖、手动收起后再次点输入框、锁屏解锁及装回键盘盖。设备须另测开机、休眠唤醒、滚动、视频、持续 CPU 与 GPU 负载及热回落。
