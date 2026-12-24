<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# WindowServer 提交追踪

在构建机重新构建并部署 NativeAdrenoMetalV2 插件，重启后测试。只更新内核不会带入这个功能。
默认关闭。以下命令创建一次性触发文件，不覆盖已有文件。触发需要管理员权限。
保持动画或滚动，插件每 64 次外部更新在后台检查一次，发现新的 root 文件时间戳后录制约 6 秒。
等输出文件写完再读取。若长时间无更新，检查插件版本、进程号和外部更新钩子。

```sh
pid=$(pgrep -x WindowServer)
trigger="/tmp/nm_ws_trigger_$pid"
sudo sh -C -c 'umask 077 && : > "$1"' sh "$trigger"
ls -lt /tmp/nm_ws_trace_"${pid}"_*
```

采集结束后用 `sudo unlink "$trigger"` 清理自己创建的触发文件。重复测试前清理旧触发文件。
输出为 mkstemp 创建的私有文件。用具体文件名替换下例的 TRACE，可省略两个驱动环参数。
使用同一次开机、同一时段的原始 GPU 和显示环，导出时尽量保留完整采集区间。

```sh
sudo cat TRACE > ws.csv
python3 tools/native-metal/ws-trace.py ws.csv --gpu gpu.bin --display disp.bin > joined.csv
```

- ticks 是 mach_absolute_time。frame 是最近一次 begin 的序号，异步回调按 cb 回查 commit 所属帧。
  跨显示器或外部更新以外的工作可能共享序号。首尾不完整帧、丢失或覆盖的事件需排除。
- commit 的 value 为分段数量。draws 和 dispatches 为现有命令计数，blits 是采集期间创建的复制编码器数。
  flags 按位为 1 直接捕获写、2 外部 IOSurface 写、4 shadow、8 present、16 倾向内联、32 事件等待。
  写入标记不证明屏幕正在被录制。
- segment 和 tail 返回的 fence 可以复用或为零。mergedInto 指向主 cb。合并表可能多行引用同一个 fence，
  不能按行数计算 GPU 提交次数。核对 gpu_ticks 和 PID，swaps 只表示显示端引用过该 fence。
- firstCommit 从 begin 到首次进入已提交状态，drain 只含排空等待。API 区间可能嵌套，不可相加。
  scheduledDone 和 completedDone 标记进入回调收尾路径。采集期间不取栈、不输出像素或对象地址。
- 先比较同一页面的正常和慢段，再分别对照视频、滚动、持续动画及电脑控制开关。
  每轮记录电源、亮度、刷新率和调频策略。统计估算更新率不能替代 Shown 事件。
