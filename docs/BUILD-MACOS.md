<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 在 Apple Silicon Mac 上构建

[构建说明](BUILD.md) · [安装、升级与恢复](INSTALL.md)

> **v0.14.0 实战记录**：合并上游 0.14.0、从源码构建并保留数据升级到 0.14.0 的完整步骤和踩坑见 [BUILD-MACOS-0.14.0.md](BUILD-MACOS-0.14.0.md)。

本页说明如何在一台 Apple Silicon Mac 上构建，不需要另一台 x86_64 Linux 电脑。支持 `tools/build bundle --from-source`（Docker + Xcode SDK/KDK + 缓存输入）和 `--prebuilt` 预构建模式，两者都包含 `--update-only`。安装和升级在 macOS 上本来就可以运行，见 [INSTALL.md](INSTALL.md)。

构建产物含 Apple 文件和本机账户数据，只能留在本机，不能放进仓库或分发。

## 与 x86_64 Linux 的不同

| 项目 | x86_64 Linux | Apple Silicon macOS（本页） |
| --- | --- | --- |
| 主机 | x86_64 Linux，需要 `/dev/kvm` | arm64 macOS，APFS 辅助虚拟机走 Hypervisor.framework（HVF），不需要 KVM |
| 必需环境变量 | 无 | `ERHAI_MACOS_SYSTEM_DISK=1`（`desktop`、`bundle` 不加会直接拒绝） |
| 依赖 | Debian/Ubuntu 的 `qemu-system-x86`、`busybox-static`、`liblzfse1`、`mtools` 等 | Xcode Command Line Tools + `brew install qemu zstd mtools` + Python 3.12 + `cryptography`；预构建模式不需要 Docker、完整 Xcode 或 KDK，源码构建还需要 Docker（x86_64 容器）以及 `--inputs` 中的 macOS SDK/KDK 缓存 |
| APFS 辅助虚拟机 | 构建自动从锁文件取 x86_64 Ubuntu 内核、头文件和模块，在本机 KVM 里运行 | **【macOS 专有】** 需要先在 arm64 Linux 上运行一次 `tools/apfs-guest-kit`，把生成的 `apfs-guest-kit-6.14.0-29-generic` 放进 `--inputs`（或用 `APFS_GUEST_KIT` 指定） |
| `mkapfs` / 系统盘 | 使用 Linux 预构建工具或编译后的工具，在 KVM 虚拟机里组装 | **【macOS 专有】** `mkapfs` 用本机 `clang` 加 `image/patches/apfsprogs-darwin.patch` 原生编译；`Project` 卷用 `hdiutil`、`newfs_apfs`、`mount_apfs`、`fsck_apfs`、`diskutil` 原生组装，写入时需要管理员 `sudo`；系统盘 `Disk` 的内容仍在 arm64 HVF 虚拟机中写入，扫描在本机挂载卷上进行 |
| 预构建包 `host-tools` | 使用其中的 x86_64 Linux APFS 工具和模块 | 不执行其中的 Linux 二进制（改用原生 `mkapfs` 和 arm64 kit），但文件仍需通过哈希与合规校验 |
| kernelcache LZFSE | 动态库 `liblzfse` | **【macOS 专有】** 没有 `liblzfse` 时脚本回退到 `/usr/bin/compression_tool`；这会使本地计算的 `drivers.backlight` 标识与由未包含该回退的脚本生成的预构建包不同，需要在本地修正 manifest 的这一个字段（见下文） |
| 空间与产物 | 输出约 35 GiB | 相同；`--output` 与 `--inputs` 放在源码目录外 |

## 准备 Mac

需要 Apple Silicon Mac、macOS、Python 3.12 或更新，以及足够的磁盘空间（约 35 GiB 输出空间，另加 Apple 输入缓存）。

```sh
xcode-select --install                 # git patch make cc/clang 等，仅首次
brew install qemu zstd mtools python@3.12
mkdir -p ~/erhai-macos
cd ~/erhai-macos
git clone https://github.com/yzddmr6/onepluspad-2pro-macos.git
cd onepluspad-2pro-macos                 # 检出包含本页的分支或提交
python3.12 -m venv "$HOME/erhai-macos/.venv"
. "$HOME/erhai-macos/.venv/bin/activate"
python -m pip install cryptography       # 首次下载/解密 Apple 文件时需要
export ERHAI_MACOS_SYSTEM_DISK=1         # 每个新终端都要设置
mkdir -p "$HOME/erhai-macos/inputs"
```

第一次挂载和写入 APFS 卷时终端会提示管理员密码。无人值守/无 TTY 环境设置 `SUDO_ASKPASS` 为一个弹窗脚本（不要把密码写进文件）：

```sh
cat > "$HOME/erhai-macos/askpass.sh" <<'SH'
#!/bin/sh
exec osascript -e 'display dialog "APFS 构建需要管理员密码" default answer "" with hidden answer' -e 'text returned of result'
SH
chmod 700 "$HOME/erhai-macos/askpass.sh"
export SUDO_ASKPASS="$HOME/erhai-macos/askpass.sh"
```

## 【macOS 专有】准备 arm64 APFS guest kit

x86_64 Linux 构建会自己下载 x86_64 辅助虚拟机；Mac 不能直接运行这套 x86_64 环境，需要一份 arm64 Linux 的 kit。在任意 **arm64 Ubuntu 24.04 虚拟机**（例如 Mac 上的 UTM/Parallels 虚拟机）中执行一次：

```sh
sudo apt-get update
sudo apt-get install -y git mmdebstrap dpkg curl tar
git clone https://github.com/yzddmr6/onepluspad-2pro-macos.git
cd onepluspad-2pro-macos
git checkout <与 Mac 相同的分支或提交>
sudo tools/apfs-guest-kit /var/tmp/apfs-guest-kit-6.14.0-29-generic
tar -C /var/tmp -czf /var/tmp/apfs-guest-kit-6.14.0-29-generic.tar.gz apfs-guest-kit-6.14.0-29-generic
```

把压缩包传回 Mac 并解压到输入目录（目录名必须匹配 `pins/image-tools.lock.toml` 的 `guest-arm64.release`）：

```sh
tar -C "$HOME/erhai-macos/inputs" -xzf /path/to/apfs-guest-kit-6.14.0-29-generic.tar.gz
ls "$HOME/erhai-macos/inputs/apfs-guest-kit-6.14.0-29-generic/release"
```

如果 kit 放在别处，设置 `export APFS_GUEST_KIT=/path/to/apfs-guest-kit-6.14.0-29-generic`。更新锁定内核或 APFS 源码后要重新生成 kit。

## Apple 输入

与 Linux 一样，首次构建会从 Apple CDN 下载约 13 GiB 的系统成员并校验，`inputs/apple/26C91/` 可放已解密文件以跳过下载。常用明文文件名（以 `pins/apple.lock.toml` 为准）：

- `141-78526-089.dmg`、`141-78703-088.dmg`、`141-78788-086.dmg`
- 三个信任缓存和 `kernelcache.release.mac17j`（缺失时会由 `tools/fetch-inputs.py` 自动补取）

文件按原名放入 `$HOME/erhai-macos/inputs/apple/26C91/`；构建只接受 SHA-256 与锁文件一致的文件。预构建模式不需要 Apple 开发者账户。

## 取得预构建包（预构建模式）

不构建源码时，需要准备与本分支 `VERSION` 对应的预构建包。

先在 Mac 上下载与 `cat VERSION` 相同版本的六个 Release 附件到本地目录（GitHub 慢时可换镜像）：

```sh
VERSION=$(cat VERSION)
PREBUILT_DIR="$HOME/erhai-macos/prebuilt-v${VERSION}-mac"
mkdir -p "$PREBUILT_DIR"
for f in erhai-prebuilt-boot.tar.zst erhai-prebuilt-userland.tar.zst \
         erhai-prebuilt-kernel.tar.zst erhai-prebuilt-host-tools.tar.zst \
         prebuilt-manifest.json PREBUILT-SHA256SUMS; do
  curl -fL --retry 5 -C - -o "$PREBUILT_DIR/$f" \
    "https://github.com/yzddmr6/onepluspad-2pro-macos/releases/download/v${VERSION}/$f"
done
(cd "$PREBUILT_DIR" && shasum -a 256 -c PREBUILT-SHA256SUMS)
```

**为什么还要改一次 manifest：** 本分支在 `tools/build-support/decompress-kernelcache.py` 加入的 `compression_tool` 回退会改变 `display_abi_version()` 的脚本哈希，从而改变 `drivers.backlight` 的本地计算值。由未包含该回退的脚本生成的 `prebuilt-manifest.json` 直接用于此分支会报 `drivers: mismatch in ['backlight']`。归档内容本身没有变化；只修正这一个字段并重算校验文件即可。其他组件若不一致说明源码或版本不匹配，不要覆盖；如果 Release 本身已由本分支脚本生成，下面的步骤不会改动 `backlight`，只会刷新校验文件。

在源码目录、已激活 venv 且设置 `ERHAI_MACOS_SYSTEM_DISK=1` 的终端中执行：

```sh
PREBUILT_DIR="$HOME/erhai-macos/prebuilt-v$(cat VERSION)-mac" python - <<'PY'
import hashlib, json, os, runpy
from pathlib import Path
pre = Path(os.environ['PREBUILT_DIR'])
build = runpy.run_path('tools/build')
pb = runpy.run_path('tools/build-support/prebuilt.py')
want, path = pb['expected_components'](build), pre / 'prebuilt-manifest.json'
manifest = json.loads(path.read_text())
got = manifest['components']
bad = []
for key, expected in want.items():
    if key == 'drivers':
        for group, value in expected.items():
            if group != 'backlight' and got.get('drivers', {}).get(group) != value:
                bad.append('drivers.' + group)
    elif got.get(key) != expected:
        bad.append(key)
if bad:
    raise SystemExit('unexpected component mismatch: ' + ', '.join(bad))
if got['drivers']['backlight'] != want['drivers']['backlight']:
    print('backlight:', got['drivers']['backlight'], '->', want['drivers']['backlight'])
    got['drivers']['backlight'] = want['drivers']['backlight']
    path.write_text(json.dumps(manifest, indent=2, sort_keys=True) + '\n')
names = ['prebuilt-manifest.json', *sorted(a['filename'] for a in manifest['archives'].values())]
(pre / 'PREBUILT-SHA256SUMS').write_text(''.join(
    f"{hashlib.sha256((pre / name).read_bytes()).hexdigest()}  {name}\n" for name in names))
print('updated', pre)
PY
(cd "$HOME/erhai-macos/prebuilt-v$(cat VERSION)-mac" && shasum -a 256 -c PREBUILT-SHA256SUMS)
```

如果以后使用的 Release 本身已由包含本分支脚本的源码生成，manifest 本来就会匹配，这一步不会改动 `backlight`，只会刷新校验文件。

## 修改默认用户名和密码

不指定 `--recipe` 时，构建使用仓库公开的默认账户 `erhai` / `yzddmr6`（自动登录、跳过设置助理），只适合试验；日常使用前应改成自己的账户。**在构建前**在仓库外写一个 recipe（例如 `$HOME/erhai-macos/account.toml`）：

```toml
[settings]
user = "myname"
password = "replace-with-your-password"
auto_login = true
accessibility_keyboard = true
skip_setup = true
```

- `user` 必须以小写字母开头，只含小写字母、数字、下划线，最长 31 个字符；`password` 不能为空且不能包含 NUL。
- 只要传了 `--recipe`，默认设置就**不会合并**：`auto_login`、`accessibility_keyboard`、`skip_setup` 等未写的键不会补默认值，不需要的键可省略。语言、时区、Wi‑Fi 国家码和额外文件见[自定义账户与文件](BUILD.md#自定义账户与文件)。
- 构建时加 `--recipe "$HOME/erhai-macos/account.toml"`（`volumes`、`desktop`、`bundle` 都接受）。recipe 含明文密码，请放在私密目录（`chmod 600`），不要提交到仓库，也不要写进日志或上传；构建产物同样不要分发。
- 已经装好 macOS 后：只改登录密码可在“系统设置 → 用户与群组”修改；要改初始短用户名、自动登录或跳过设置助理等构建期默认值，需要用新 recipe 按 [INSTALL.md](INSTALL.md) 只重装 macOS。

## 构建

源码构建示例（需要 Docker、Xcode Command Line Tools，以及 `--inputs` 中已有的 Apple SDK/KDK 和输入缓存）：

```sh
cd "$HOME/erhai-macos/onepluspad-2pro-macos"
export ERHAI_MACOS_SYSTEM_DISK=1
export APFS_GUEST_KIT="$HOME/erhai-macos/inputs/apfs-guest-kit-6.14.0-29-generic"
export DOCKER_HOST="unix://$HOME/.docker/run/docker.sock"   # 按本机 Docker 设置调整
tools/build bundle --from-source \
  --inputs "$HOME/erhai-macos/inputs" --output "$HOME/erhai-macos/build" \
  --layout android-macos --model opd2413 --disk-sectors 124196864 \
  --recipe "$HOME/erhai-macos/account.toml"
```

`--layout android-macos` 默认把 Android `userdata` 设为 128 GiB（本 fork 默认值，可显式传 `--android-gib 16` 改回）。`--disk-sectors 124196864` 对应 512 GB 机型；其他容量先按 `tools/install inspect` 输出确认。

预构建模式示例（无需 Docker、完整 Xcode 或 KDK）：

```sh
cd "$HOME/erhai-macos/onepluspad-2pro-macos"
export ERHAI_MACOS_SYSTEM_DISK=1
export APFS_GUEST_KIT="$HOME/erhai-macos/inputs/apfs-guest-kit-6.14.0-29-generic"
tools/build bundle --prebuilt "$HOME/erhai-macos/prebuilt-v$(cat VERSION)-mac" \
  --inputs "$HOME/erhai-macos/inputs" --output "$HOME/erhai-macos/build" \
  --layout macos
```

保留 Android 并带自定义账户的预构建模式示例：

```sh
tools/build bundle --prebuilt "$HOME/erhai-macos/prebuilt-v$(cat VERSION)-mac" \
  --inputs "$HOME/erhai-macos/inputs" --output "$HOME/erhai-macos/build" \
  --layout android-macos --recipe "$HOME/erhai-macos/account.toml"
```

`--layout` 还支持 `linux-macos`、`android-linux-macos`。构建按顺序执行 Preflight →（预构建模式）校验并展开预构建包 → XNU 内核 → RAM 安装环境 → Desktop（Apple 输入、Project 卷、用户态/内核集合、系统盘、信任缓存、`BOOT.BIN`）→ Stage 0 → 打包。Preflight 会检查主机工具、Docker、磁盘和 Apple 输入；macOS 源码构建还会检查固定提交的 git 源是否有本地缓存，缺少缓存且对应 GitHub/GitLab 主机在短超时内不可达时，Preflight 会一次性列出具体仓库和提交并立即退出，不再等到 RAM installer 或 Desktop 阶段才卡在惰性拉取。首次构建在 Apple 下载和系统盘组装处较慢；复用 `inputs/products/` 缓存后，M2 Pro 上构建 `--update-only` 约十分钟量级。完成后输出在 `--output` 下的 `bundle-<布局>/`。

只构建升级包时在当前命令上加 `--update-only`，输出 `update-<布局>/`（不含 `disk.sparse` 等系统盘文件）：

```sh
tools/build bundle --from-source \
  --inputs "$HOME/erhai-macos/inputs" --output "$HOME/erhai-macos/build" \
  --layout android-macos --update-only
python tools/install update --serial SERIAL \
  --bundle "$HOME/erhai-macos/build/update-android-macos" --work "$HOME/erhai-macos/update-work"
```

`tools/install update` 先只读预览（核对 `Installed VERSION`、`Candidate VERSION`、`boot_a` 是否 `unchanged` 或需要 `re-hook`）；确认后加 `--execute`。升级只更新 ESP 启动组件，保留 Android/macOS 分区和用户数据；安装器在 macOS 上可直接运行，Linux 专属的 udev 规则不需要。

## 排错

| 信息 | 处理 |
| --- | --- |
| `macOS hosts do not support the single-container system disk yet ... (prototype: ERHAI_MACOS_SYSTEM_DISK=1)` | 设置并导出 `ERHAI_MACOS_SYSTEM_DISK=1` 后重试 |
| `source: ... has no local cache ... and github.com:443 is unreachable` / 同类 GitLab 信息 | Preflight 已在构建前发现缺少固定提交的本地缓存且网络主机不可达；按提示把对应仓库放进 `inputs/git/...`、放入 `inputs/<name>-<commit8>.tar.gz` 或设置对应归档环境变量，或恢复网络后重试 |
| `drivers: mismatch in ['backlight']` / `Prebuilt release does not match` | 按上文 manifest 修正步骤处理；若出现其他组件名，确认分支/版本与 Release 一致，不要覆盖 |
| `APFS guest kit ... is missing` | 在 arm64 Linux 上生成并放到 `inputs/apfs-guest-kit-6.14.0-29-generic`，或设置 `APFS_GUEST_KIT` |
| `neither liblzfse nor /usr/lib/libcompression.dylib is available` | 使用带 `libcompression` 的 macOS，或 `brew install lzfse` 后重试 |
| `Python package cryptography not found` | 在已激活的 venv 中执行 `python -m pip install cryptography` |
| 构建卡在 `sudo` / 对话框没有反应 | 在普通用户终端运行并输入管理员密码；无 TTY 时按上文设置 `SUDO_ASKPASS` |
| Apple 下载很慢或中断 | 重试；已下载的 `.part` 可续传；也可把已解密的明文成员按原名放进 `inputs/apple/26C91/`，构建校验 SHA-256 后跳过 |
