<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# NativeMetal A830 的 IR3 分配失败处理

个人实验分支 `fix/a830-ir3-spill` 基于 `experimental/erhai-native-metal-a830` 的 0dc89e8。今后将 BapiGso 更新原样导入后者，再在修复分支合并后者。不要把本补丁写回 userland/nativemetal。变更 Mesa pin 后需重新核对补丁上下文、IR3_PASS 返回值以及 ir3_spill 的所有返回路径。

## 症状和范围

55 份 WebKit GPU 报告都在 ir3_spill +824 写零地址，52 份关联 Clash Verge。故障指令写入第二个距离数组的第一个元素。此处的 Malloc 虚拟区域大小不能直接解释为物理内存。尚未证实分配器失败的具体资源限制。

tools/build 在重置 NativeMetal 专用 Mesa 工作树后应用补丁。外层图形产品哈希和内层 Meson 标记都计入补丁内容。未修改 Turnip、系统安全策略和上游源码副本。补丁不限制内存峰值，也不保证显示结果。其他 Mesa 分配点仍可能失败。

## 构建机验收（未执行）

1. 执行正常的 native-metal 源码构建。核对输出目录 native-metal/mesa 下的 git diff 只包含 ir3_spill.c 与 ir3_ra.c。更新补丁时验证即使复用输出目录也会重新构建。不要使用旧预构建图形包。
2. 在独立测试构建中用会触发 spill 的片段着色器，逐次模拟 spill 上下文、块数组、首行及后续行的 next_use_start 和 next_use_end、tmp_next_use 分配返回 NULL。每次仅失败一处，禁止在日用系统耗尽内存来复现。
3. 验证已分配的 spill 上下文及子数组释放，ir3_ra 返回 -1，ir3_compile_shader_nir 走 out，create_variant 返回 NULL，不写入变体缓存。检查主编译路径返回 NM_AIR_ERR_IR3_COMPILE_FAILED，无空指针、重复释放或泄漏。撤除故障后同一着色器正常编译。
4. 使用无故障注入的镜像核对已安装驱动 UUID。重复打开 Clash Verge、切换页面、滚动和重新打开窗口，观察显示是否正确及新增 WebKit GPU 报告。对照原版约两小时观察窗口，另测同花顺和普通网页。即使无崩溃，若有黑屏、缺图或反复编译，也不能通过验收。
