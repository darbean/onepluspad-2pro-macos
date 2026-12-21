# 个人设备上的绿联播放器兼容性实验

仅限一加平板 2 Pro 的 macOS 27.3 26C62。独立于键盘驱动，构建系统镜像不会修改绿联。仓库不包含客户端、登录信息或厂商二进制。

## 复现和对照

1. 客户端 1.22.0（1.22.0.2457）使用 Electron 43.8.8。内置播放器 1.18.0 使用 Electron 20.3.12，位于客户端 Contents/Resources/public/darwin/video-player.app。
2. 独立启动原播放器，使用临时 user-data-dir 和 --js-flags=--jitless。日志显示关闭 expose_wasm，随后仍收到 SIGTRAP。崩溃点 WasmCodeManager +92 对应 pthread_jit_write_protect_supported_np 返回零后的断点。尚未进入解码。无需重复触发崩溃。
3. 对比同版本只读 DMG 与已安装客户端，主程序、主 Electron 框架二进制、ugosAddon.node、nasplayer 和两份 app.asar 分别一致。两边的 codesign 校验都报错，文件一致不能证明来源可信。原安装目录仅用于读取。
4. 本机实验把播放器 Resources 放在独立目录，搭配主程序的 Electron 框架、启动程序和四个 Helper，在副本中保留播放器的可执行文件名。按副本实际 ASAR 头更新完整性元数据。副本使用临时签名，不继承额外授权。测试前后比对两份 app.asar，未改变应用脚本。
5. 主运行时覆盖模块导入的 53 个 Node-API 符号，独立加载成功，但有 BaseView 重名警告。初次启动报 Unable to find helper app。把 Helper 包名、内部可执行文件和 CFBundleExecutable 同步匹配后，独立副本在未传播放任务的情况下于 7 秒超时前自行退出，退出码 0。没有据此确认窗口或解码正常。
6. 完整测试副本首次通过 open -n 启动返回 -128。需确认实际进程来自副本，再测试首帧、音频、拖动进度、全屏与第二次打开。不要同时运行原版，不要将临时签名副本用于日常登录或传输。
