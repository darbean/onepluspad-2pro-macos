<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# ErhaiKeyboard 0.1.0 跨应用测试记录

基线 experimental/erhai-vkeyboard，提交 de59a60，使用 app/ErhaiKeyboard-0.1.0.zip 中的 arm64 临时签名应用。未本机编译。压缩包 SHA-256 与仓库声明一致，codesign --verify --strict 通过。测试副本在 ~/Applications/ErhaiKeyboard.app，目标为文本编辑的空白文稿。

- 预编译程序 --smoke 输出 Panel smoke PASS，覆盖停靠与浮动窗口基本布局。独立模拟器需编译，未运行。
- 手动添加辅助功能授权、重启、移除后重新添加并再次重启，仍显示「请在辅助功能中允许此 App」。
- 12:44:39 系统记录 kTCCServiceAccessibilityPerTarget 为 Allowed。12:45:39 新进程对 kTCCServicePostEvent 预检 authValue=0。两项权限的记录不同，尚不能证明具体目标的事件投递会成功。
- Source/App.swift 的 connect() 先检查 CGPreflightPostEventAccess()，失败时不绑定目标。tap() 也检查同类权限。此轮未进入跨应用发键阶段。真实四方向、按键重复、焦点、切换断开、空白区和撤权均未验收。
- 建议区分权限不足与无前台目标，在用户主动点连接时通过 CGRequestPostEventAccess() 请求发键授权并重新预检，拒绝时不投递。macOS 27.3 SDK 有 kAXTrustedCheckOptionTargetBundleIdentifier，可辅助诊断目标应用的 AX 状态，不能用来代替 PostEvent 授权。需远端构建验证。

## 0.1.1 后续实测

本次仅串行构建独立应用，模拟投递、拒绝授权、焦点切换、四种布局和面板自检通过。临时签名与旧版不同。用户为新版授予整机控制后，重启应用发键预检通过，用户反馈手动连接可用。尚未验证仅授予文本编辑权限是否足够，也未完成跨应用四方向回归。参见 [后续设计](../native-behavior.md)。
