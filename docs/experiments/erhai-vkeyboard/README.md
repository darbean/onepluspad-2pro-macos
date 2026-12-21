<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 一加平板 2 Pro 竖屏键盘触摸错位调查
## ErhaiKeyboard 0.1.0 · 跨应用实验

[下载应用和源码](https://github.com/darbean/onepluspad-2pro-macos/raw/refs/heads/experimental/erhai-vkeyboard/docs/experiments/erhai-vkeyboard/app/ErhaiKeyboard-0.1.0.zip) · [真机操作说明](app/README.md) · [设计范围](design.md)

应用需手动授权并连接前台编辑器。主机模拟及窗口自检通过，跨应用真机结果待反馈。SHA-256 `a3d1ae62021d3caa09911e89e82f6baa282be10c750930b56aa8e1788e4662d7`。

![浮动键盘](app/preview.png)


## v0.14.0 真机测试

[下载 ErhaiPanel.zip](https://github.com/darbean/onepluspad-2pro-macos/raw/refs/heads/experimental/erhai-vkeyboard/docs/experiments/erhai-vkeyboard/panel/ErhaiPanel.zip) · [操作说明](panel/README.md) · [实验设计](next.md)

解压后收起系统辅助功能键盘，在解压目录执行 `./Panel`。[39b97c8 实机报告](panel/ErhaiPanel-39b97c8-test.md)记录了独立输入框的测试结果。四个方向手指点按 16/16、横屏鼠标点按 4/4 均命中并保持焦点。下文为此前调查记录。

这是实验分支的历史诊断资料。没有合入 PR #373，没有修改驱动、启动服务、默认设置或刷机包。先读[实测记录](observations.md)，其中包含复现步骤、原始触点、换算值和两个方向的窗口测试。

## 版本与结论

- 分支基线为 `macos-host-build-v0.13.2` 的 `58385bb948f9da30864fed9fe408efc3870edc5d`，VERSION 为 0.13.2。此前调查参照 0.13.1 分支的 `69ef4d0`，实机为 macOS 27.3（26C62），安装镜像的精确 SHA 未确认。
- 两个提交的 `drivers/board/erhai/touch/`、`drivers/common/include/TouchRotation.h`、`drivers/soc/sensors/Sm8750Rotate/` 和 `userland/osk/` 内容一致。没有在 0.13.2 镜像重跑本组测试。
- 普通应用触摸与鼠标点系统键盘正常。竖屏键盘的错键和键盘外误触符合“将物理面板坐标直接按旋转后的桌面宽高缩放”的预测。尚未观察到系统键盘进程内部实际使用的坐标。
- AppKit 兼容鼠标路径在两个竖屏方向共命中 6/6。直接触摸路径未获得样本。不能据此宣称替代键盘已解决竖屏问题。

## 已排查的输入路径

| 位置 | 证据及限制 |
|---|---|
| 自动旋转 | [sm8750-rotated.m](../../../drivers/soc/sensors/Sm8750Rotate/daemon/sm8750-rotated.m) 读取实际显示角度后更新触控服务。日志中两次 90° 的同步耗时为 22、14 ms，270° 为 18 ms。 |
| 面板与 HID | 3392 × 2400 像素，274 × 193 mm，8 个手指槽，49 字节报告，X/Y 逻辑范围 0–32767。Built-In、DisplayIntegrated、DigitizerCollectionDispatch 均开启，displayUUID 匹配内屏，事件发送错误计数为 0。 |
| 坐标 | [TouchNative.h](../../../drivers/board/erhai/touch/TouchNative.h) 使用面板轴。手写笔独立处理。小米[参考驱动](https://github.com/lenzhang/UniXNU-xiaomipad8pro/blob/ba3f4c833e93e47a319d8a6668f6b2baf06d4311/package/PianoTouch/PianoTouch.cpp) 支持两种轴，默认也使用面板轴。未找到能可靠关闭 BackBoard 旋转的设备属性。全局旋转有二次转换风险。 |
| 辅助功能框架 | 独立调用 displayIDForSenderID: 得到内屏。denormalizePoint:toScreen: 在 0° 和 90° 下均按桌面宽高缩放并翻转 Y 轴，没有交换轴。该函数的输入是否已经旋转取决于调用者。 |
| 事件过滤 | 键盘进程的注册列表包含会话级主动过滤器。不能由此推断真实事件经过哪个回调，或另一个进程能提前、独立改变其命中坐标。现有 [erhai-osk](../../../userland/osk/erhai-osk.m) 负责显隐。未验证可以安全地单独拦截键盘触摸。 |

**不要复做禁用触摸实验。** Sidecar 开关一度影响普通应用，恢复偏好值后仍需收起键盘才恢复触摸。仅归档只读查询脚本。键盘外也出现过误触，单纯覆盖可见窗口无法保证解决。

## 诊断脚本索引

[probes](probes/) 是手工实验快照，不接入构建或 CI。下列命令以该目录为当前目录，使用 macOS ARM64 和 Python 3.12。涉及 ctypes 和特定系统版本的私有接口，系统升级后需复核 ABI。仅在空白测试环境使用，不在登录、密码或敏感输入界面测试。脚本不写入诊断日志文件，终端会显示坐标。

| 命令 | 范围 |
|---|---|
| `python3 direct_view.py` | 系统键盘收起，依次点 1、2、3，再转到另一竖屏方向。仅统计 NSTouchTypeDirect，若只出现 mouseDown 则数字不变，可关闭窗口。 |
| `python3 direct_or_mouse.py` | 同上，也接收窗口内 mouseDown，输出区分事件类型。两个脚本均最多 240 秒。 |
| `python3 osk_bounds.py` | 系统键盘开启、90° 居中。空白输入框和两个外部标记，手工观察，120 秒超时。 |
| `python3 sidecar_check.py` | 只查询当前禁用标志，未包含切换代码。 |
| `python3 touch_probe.py --targets` | 独占测试时段，非独占打开 NT36536，依次点三个按钮中心。按时间配对按钮与原始触点，120 秒超时。 |
| `python3 osk_four.py --four` | 使用实测记录中的固定键盘位置、尺寸和 90° 方向，依次点 G H Y B，最多 90 秒。先核实键盘未移动。 |

最后两个脚本会接收整块内置触摸屏的原始报告，不能限制设备只上报窗口内的触点。仅在本人明确同意的测试期间运行，期间不要进行无关操作。只输出测试点或指定区域内的样本。未传参数时只验证设备打开和关闭。没有写入权限、键盘注入或系统开关修改步骤。

## 下一步

参考 [设计 #372](https://github.com/yzddmr6/onepluspad-2pro-macos/issues/372) 与 [PR #373](https://github.com/yzddmr6/onepluspad-2pro-macos/pull/373)，审阅版本为 `bd9357181e65c5d0ab47fc896b9bb851c058cc1f`。该实现使用替代键盘，涉及虚拟 HID 设备、辅助功能权限、锁屏和默认配置变化。先在独立环境验证非激活面板的两条输入路径、焦点保持、直接触摸与鼠标重复投递、窗口外误触和全部旋转方向。再决定是否移植。构建和重型测试留给远端。
