<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 由实测回到 TurnipMetal

本次固件为 [1c5aa951](https://github.com/darbean/onepluspad-2pro-macos/commit/1c5aa951c8f6830d7ae3f1d567679e142fc5d5d4)，[Mesa 固定版本](https://github.com/darbean/onepluspad-2pro-macos/blob/1c5aa951c8f6830d7ae3f1d567679e142fc5d5d4/pins/mesa.lock.toml)为 410402205e4a54f6b596f30afbfa48903b2a574b。以下区分日志直接证明的事实、源码能推断的行为和仍未知的硬件开销。

## 哪条路径在执行

1. [RenderEncoder.mm](https://github.com/darbean/onepluspad-2pro-macos/blob/1c5aa951c8f6830d7ae3f1d567679e142fc5d5d4/userland/metal/driver/RenderEncoder.mm) 第 365–398、443–465 行记录实际选中的管线、片元阶段直接绑定和裁剪。第 171–191 行将裁剪限制在目标范围。真正在屏幕上着色多少还取决于几何、深度和模板等。全屏裁剪意味着允许在全屏范围绘制，小图元也可以用全屏裁剪。无法通过纹理尺寸推断归属应用或实际片元数。
2. [FrameTrace.h](https://github.com/darbean/onepluspad-2pro-macos/blob/1c5aa951c8f6830d7ae3f1d567679e142fc5d5d4/userland/metal/driver/FrameTrace.h) 第 146–157 行中 sources=2 表示普通未压缩的 IOSurface 绑定，当前命令缓冲区未识别到更早的写回。结合 [Texture.mm](https://github.com/darbean/onepluspad-2pro-macos/blob/1c5aa951c8f6830d7ae3f1d567679e142fc5d5d4/userland/metal/driver/Texture.mm) 第 179–184、363–406 行，其直接导入选择线性布局。没有给这组打到压缩、额外复制、编码转换或可写标记。该结论仅覆盖这些绑定，不能推广到所有帧缓冲。
3. [heap.cc](https://github.com/darbean/onepluspad-2pro-macos/blob/1c5aa951c8f6830d7ae3f1d567679e142fc5d5d4/userland/metal/backend/heap.cc) 第 128–138 行中 filters=18 为缩小和放大线性，无 mip 与各向异性标记。本机 Metal SDK 的 MTLPixelFormat.h 第 103 行把 80 定为 BGRA8Unorm。[Pipeline.mm](https://github.com/darbean/onepluspad-2pro-macos/blob/1c5aa951c8f6830d7ae3f1d567679e142fc5d5d4/userland/metal/driver/Pipeline.mm) 第 100–114 行中 blends=1 表示 RGB 预乘混合，无法据此确定实际像素透明度。每笔记录为单视口、三角形列表、索引数 6、实例数 1。
4. [Mesa 补丁 0007](https://github.com/darbean/onepluspad-2pro-macos/blob/1c5aa951c8f6830d7ae3f1d567679e142fc5d5d4/userland/metal/mesa/0007-tu-autotune-Tune-a-compositor-s-passes.patch) 第 296–318、382–397 行，掩码 6 的附件回读位为 0。对应的是纹理加混合。触发有序回读的冲刷单独计时。标记在主命令流内按瓦片发出，含计数屏障，邻接状态也可能计入。逻辑序号 6 与掩码 6 是不同字段。
5. [A830Dcvs.cpp](https://github.com/darbean/onepluspad-2pro-macos/blob/1c5aa951c8f6830d7ae3f1d567679e142fc5d5d4/drivers/soc/gpu/Sm8750Gpu/adreno830/A830Dcvs.cpp) 第 415–450、480–490、516–565、622–625 行表明当前日志支持核对成功请求和档位加权窗口。不能用它们证明逐周期 GPU 实频、内存实际吞吐或着色器占用率。实测也不支持对这批帧继续抬高请求。

## 编译器方向的排除与保留

[texture.cpp](https://github.com/darbean/onepluspad-2pro-macos/blob/1c5aa951c8f6830d7ae3f1d567679e142fc5d5d4/userland/metal/compiler/texture.cpp) 第 94–96 行在初始翻译时设置了纹理及采样器的非一致索引标记。[stage_io.cpp](https://github.com/darbean/onepluspad-2pro-macos/blob/1c5aa951c8f6830d7ae3f1d567679e142fc5d5d4/userland/metal/compiler/stage_io.cpp) 第 132–141、194–198 行通过推送常量地址读取只读参数记录。[machine_code.cpp](https://github.com/darbean/onepluspad-2pro-macos/blob/1c5aa951c8f6830d7ae3f1d567679e142fc5d5d4/userland/metal/compiler/machine_code.cpp) 第 35–58、111–119 行构造描述符并交给 Turnip 处理。

固定版本的 [IR3 优化阶段](https://github.com/chaotic-cx/mesa-mirror/blob/410402205e4a54f6b596f30afbfa48903b2a574b/src/freedreno/ir3/ir3_nir.c#L1612-L1620) 会对存在标记的着色器运行分析。[NIR](https://github.com/chaotic-cx/mesa-mirror/blob/410402205e4a54f6b596f30afbfa48903b2a574b/src/compiler/nir/nir_opt_non_uniform_access.c#L251-L270) 可以清掉已证明一致的访问标记。[IR3 发码](https://github.com/chaotic-cx/mesa-mirror/blob/410402205e4a54f6b596f30afbfa48903b2a574b/src/freedreno/ir3/ir3_compiler_nir.c#L3675-L3685) 再检查保留下来的标记。另有[着色器前导程序优化](https://github.com/chaotic-cx/mesa-mirror/blob/410402205e4a54f6b596f30afbfa48903b2a574b/src/freedreno/ir3/ir3_nir.c#L1694-L1718)。本次管线 13 在这些步骤后的真实指令和寄存器使用量尚不可见。直接全局去掉非一致索引标记可能影响真正按片元索引的绘制，现有证据不足。

## 下一轮优先级

1. 沿 [backend/shader.cc](https://github.com/darbean/onepluspad-2pro-macos/blob/1c5aa951c8f6830d7ae3f1d567679e142fc5d5d4/userland/metal/backend/shader.cc) 的 loadShader 和 [Pipeline.mm](https://github.com/darbean/onepluspad-2pro-macos/blob/1c5aa951c8f6830d7ae3f1d567679e142fc5d5d4/userland/metal/driver/Pipeline.mm) 的最终管线创建路径，优先关联当前命令流实际所用的片元变体。固定版 [ir3_shader_variant](https://github.com/chaotic-cx/mesa-mirror/blob/410402205e4a54f6b596f30afbfa48903b2a574b/src/freedreno/ir3/ir3_shader.h#L701-L741) 有可复用的编译信息。先核实数据是否跟随缓存反序列化、链接后是否仍为同一变体，再按管线首次被采到时记录指令类别、寄存器和溢出等汇总。避免在每笔绘制发额外等待，避免依赖进程启动时已经打开调试日志。只保留统计，避免采集任何着色器内容。
2. 在独立的 M2 Pro 构建中准备受控工作负载，再在平板运行。固定管线工作量、裁剪矩形、覆盖范围、格式和采样，单独改变输入纹理大小、线性与最近邻过滤、混合及常量访问方式。逐个对照，校验相同语义分组的画面。不要在真实桌面静默强改混合或采样。
3. 需要同步分析其余纹理混合组。即便以诊断样本直接扣除末段，剩余中位仍有 5.568 ms。应以不加组内计时的主段、后续阶段与实际显示更新作为验收指标。
