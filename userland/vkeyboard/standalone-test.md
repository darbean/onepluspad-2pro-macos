<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 独立键盘验证记录

基线为上游 dev 3b61ee1 和 #373 bd93571。三个提交线性集成至 8a1e81c，解决 image/seed_settings.py 冲突时保留显示偏好，键盘沿用 PR 的登录设置。请勿在没有备用输入设备时直接部署该镜像，PR 会关闭系统登录键盘。

- 本机仅串行构建 arm64 独立副本，未安装 LaunchAgent。布局和报告测试通过，镜像偏好 12 项通过。代码集成时 pr-check --no-tests 无 FAIL，9 条 CHECK。未运行完整主机测试、镜像构建或登录验证。
- 普通临时签名验证通过。应用运行 4 秒，多次报告创建虚拟 HID 失败，未发现注册设备。
- 另一临时签名副本仅声明 com.apple.developer.hid.virtual.device，未加入私有权限。系统在启动时终止进程，崩溃报告显示 CODESIGNING / Taskgated Invalid Signature。此结果仅覆盖临时签名副本。
- 正式构建由 build.py 生成 arm64e 应用并使用项目签名工具，经 tools/build-support/utilities.py 纳入系统交付。两种构建条件不同。需要获准的签名及部署环境验证，不能把普通应用的无障碍授权视为 HID 授权。

未发送测试按键。下一轮先确认系统接受签名、虚拟键盘成功注册、外接键盘判断排除自身，再在空白文稿测试四方向、焦点切换、组合键释放、输入法与退出恢复。保留现有系统键盘作为退路。
