<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 在 Apple Silicon Mac 上构建并保留数据升级到 v0.14.0（实战记录）

[构建说明](BUILD.md) · [在 Mac 上构建](BUILD-MACOS.md) · [安装、升级与恢复](INSTALL.md)

本文记录一次真实的电脑路线升级：一台已用电脑路线装好 macOS 0.13.2 的一加平板 2 Pro（OPD2413，16+512GB，`android-macos` 布局、`--android-gib 128`、自定义账户 recipe），在一台 Apple Silicon Mac（M2 Pro / 16GB）上合并上游 v0.14.0、从源码构建完整 bundle，再用 `tools/install update` 保留数据升级到 0.14.0 的完整过程，以及踩到的坑和修法。

先说三条结论：

- **保留数据只能用电脑路线 `tools/install update`。** 0.13.x 是从电脑装的，ESP 上没有平板安装器要的 `EFI/DARWIN/scan/` 扫描结果，所以官方 `installer.img` 的欢迎屏只会给“重装 macOS”（清空 macOS 数据）或“全新安装”，不会出现“更新到 0.14.0”。
- 本次升级只写了 ESP 上的启动组件和 `boot_a`；System/Preboot 卷与 Data 卷都没有写（预览显示 System 是 bundle 自己那一份，`the macos partition is not written`）。Android 分区也没动。
- 0.14.0 的构建流程和 pin 与 0.13.x 差别很大（新的平板安装器 UI、`linux-sm8750` 源码、`ubuntu-pad2pro-v1.0.2-setup-boot.img` 等）。**0.13.x 时命中缓存的步骤（RAM 安装器）这次会真正跑一遍**，所以 Mac 主机侧还会暴露若干以前没走到的问题；下文都给了修法，其中代码修法已经在本分支里。

## 0. 本次涉及的分支与提交

| 提交 | 内容 |
|---|---|
| `190aa67f`（上游 `v0.14.0` tag） | 上游 0.14.0 |
| `4d6fb0cb` | 把上游 v0.14.0 合入本机 Mac 主机移植（6 个冲突） |
| `b1da6ab8` | 0.14.0 的 Mac 主机修复（tarfile 回退等） |
| 本文所在提交 | 教程 |

分支：`macos-host-build-v0.14.0`（fork `darbean/onepluspad-2pro-macos`）。

## 1. 前置条件

- Apple Silicon Mac（实测 M2 Pro 16GB），macOS。
- Xcode Command Line Tools、Docker Desktop（**打开 Rosetta x86_64 模拟**）、`brew install qemu zstd mtools`。
- Python 3.12 的 venv + `cryptography`。
- arm64 Linux 上做的 APFS guest kit（`tools/apfs-guest-kit`，目录名 `apfs-guest-kit-6.14.0-29-generic`）放在 `--inputs` 里，或 `APFS_GUEST_KIT` 指向它。做法见 [BUILD-MACOS.md](BUILD-MACOS.md)。
- 平板已经是 0.13.x 电脑路线安装；**旧的 bundle 和 `--work` 目录留着**（回退和续跑要用）。
- 约 75 GiB 的构建输出空间。

环境变量（每个新终端都要）：

```sh
export ERHAI_MACOS_SYSTEM_DISK=1
export APFS_GUEST_KIT="$HOME/erhai-macos/inputs/apfs-guest-kit-6.14.0-29-generic"
export DOCKER_HOST="unix://$HOME/.docker/run/docker.sock"
export PATH="$HOME/erhai-macos/.venv/bin:/Applications/Docker.app/Contents/Resources/bin:/opt/homebrew/bin:$PATH"
```

`PATH` 里 venv 在最前面很关键，原因见 §3.1。

## 2. 合并上游 v0.14.0

```sh
git fetch origin main --tags          # 得到 v0.14.0 / 190aa67f
git switch -c macos-host-build-v0.14.0 macos-host-build-v0.13.2
git merge v0.14.0
```

6 个冲突及处理：

| 文件 | 上游 0.14.0 的变化 | 处理 |
|---|---|---|
| `VERSION` | 0.14.0 | 取上游 |
| `userland/metal/patches/series` | 新增 `metallib-format-2-2.patch` 等 | 取上游。本机 fork 的两个 Metal 补丁（`mtlb-2-2-optional-extended-header.patch`、`macos-qos-test-closure.patch`）已被上游 6b6214cc / 2bf0ac8e 覆盖，删掉补丁文件并把 `tests/host-tests.toml` 里对 `macos-qos-test-closure.patch` 的引用去掉 |
| `image/apfs_vm.py` | 新增 `Local` 工具类与 `local_job`（在平板安装器里用） | 保留上游的 `Local`/`local_job`，同时保留我们的 `DARWIN` 分支、`guest_kit()`、`_binaries(tools=None)` 和 `job()` 的 aarch64/HVF 分支 |
| `image/apfs-tools/scripts/apfs-add-volumes.py` | 重写为 `Volume`/`Transaction` 类，`empty_volume(path, name, sensitive, uuid)` 返回 `Volume` | 取上游；只把 `unshare -r` 换成 `AS_ROOT`（macOS 上为空） |
| `image/system_disk.py` | `copy_into` 加块设备分支；`volume_tools(mkapfs=None)` | 保留上游，`copy_into` 的 fallback 条件并上 macOS（`device or not hasattr(os,'copy_file_range')`）；`isc_container` 用 `tools.AS_ROOT` |
| `image/trust_gate.py` | `scan()`/`_scan()` 多了 `tools`、`layout` 参数（平板安装器传入 `Local`） | 把我们的 Darwin 原生扫描路径适配到新签名，`disk_volumes(root_image, layout)` 等 |

另外 0.14.0 把 `empty_volume` 的返回类型换了，我们的 `tests/image/test_macos_host.py` 里 `test_darwin_mkapfs_scratch_consumers` 要跟着改成 `Volume` API（`volume.apsb`、`volume.fs_nodes`，`free_slots()` 用 `NX_MAX_FS`/`NX_FS_OID` 自己算）。

合并后建议先跑：

```sh
export APFS_GUEST_KIT=...
python -m unittest discover -s tests/image -p 'test_*.py'   # 本次 68 tests OK
python -m unittest discover -s tests/build -p 'test_*.py'   # 本次 49 tests OK (2 skipped)
```

`test_macos_host.py` 要挂载 APFS 磁盘镜像（hdiutil/newfs_apfs），在受限沙箱里会报 `Operation not permitted`，需要在普通终端里跑。

## 3. 构建时踩的坑

### 3.1 `ModuleNotFoundError: No module named 'tomllib'`

0.14.0 新增的 `boot/installer/ui/build` 是 `#!/usr/bin/env python3` 直接执行的。Mac 上 `/usr/bin/python3` 是 3.9，没有 `tomllib`；构建用的 venv 是 3.12。

修法（不用改代码）：把 venv 的 `bin` 放在 `PATH` 最前面，让 `python3` 解析到 3.12。`python3 -c 'import sys,tomllib; print(sys.version)'` 确认。

### 3.2 `linux-sm8750` 源码拉不下来

0.14.0 新 pin：`pins/kernel-build.lock.toml` 的 `linux_boot.source=https://github.com/yzddmr6/linux-sm8750.git`，commit `e8702034…`。`tools/build` 的 `checkout` 用 `git fetch --depth=1 origin <sha>`，这个内核源码约 275MB，网络不稳时会在 sideband 断开（`unexpected disconnect while reading sideband packet`）。

可用的绕法（本次用的）：下载 codeload 的 tarball，再做一次 `--filter=blob:none` 的浅抓取，把 `.git` 和 HEAD 拼起来：

```sh
SHA=e87020348141086978e542fcd9661fbf4359e82a
# 1) 工作树（约 222 秒）
curl -L --retry 2 -o /tmp/linux-sm8750.tar.gz \
  "https://codeload.github.com/yzddmr6/linux-sm8750/tar.gz/$SHA"
OUT=build-v014/ram-installer/linux-src
mkdir -p "$OUT"
tar -xzf /tmp/linux-sm8750.tar.gz -C "$OUT" --strip-components=1
# 2) 只要 commit/tree 的浅抓取（约 4 秒、4MB）
git init /tmp/lsm; git -C /tmp/lsm remote add origin https://github.com/yzddmr6/linux-sm8750.git
git -C /tmp/lsm fetch --filter=blob:none --depth=1 origin "$SHA"
cp -R /tmp/lsm/.git "$OUT/.git"
printf '%s\n' "$SHA" > "$OUT/.git/HEAD"
git -C "$OUT" rev-parse HEAD   # 应输出 $SHA
```

`tools/build` 的 `checkout` 看到 `$OUT/.git` 存在且 HEAD 等于 pin 就跳过拉取。也可以多试几次原命令；网络好时它会自己成功。

### 3.3 Docker Desktop + Rosetta：`tar: ... Cannot mkdir: Function not implemented`

0.14.0 的 RAM 安装器要在 `linux/amd64` 容器里 `dpkg-deb -x` 解 70 多个 Ubuntu deb，还要解 rustc。容器里的 GNU tar 在 Rosetta 下建嵌套目录会返回 `ENOSYS`（`Function not implemented`）——Python 的 `mkdir` 正常，只有 GNU tar 会挂。这是本机首次走到这段代码（0.13.x 的 RAM 安装器是命中缓存的）。

修法（已在 `b1da6ab8`）：

- `tools/build-support/deb_extract.py`：`dpkg-deb` 失败时回退到 Python `tarfile`；zstd 包用 `filter='fully_trusted'`（里面有 `sitecustomize.py` 这样的绝对 symlink，`filter='data'` 会拒绝）。
- `tools/installer-build` 的 `rust_archive()`：解 rustc 的 `.tar.xz` 改用 `tarfile`。

### 3.4 `apfsprogs` 的 git clone 被网络打断

系统盘组装时 `image/apfs_macos.py` 的 `mkapfs()` 会临时 `Tools.source('apfsprogs')`（每次重新 clone）。网络差时会失败（`Error in the HTTP2 framing layer` / `Empty reply from server`）。

绕法：完整 clone 一次，然后用 git 的 URL 重写让它走本地：

```sh
git clone --no-checkout https://github.com/linux-apfs/apfsprogs "$HOME/erhai-macos/apfsprogs-full"
export GIT_CONFIG_COUNT=1
export GIT_CONFIG_KEY_0="url.file://$HOME/erhai-macos/apfsprogs-full.insteadOf"
export GIT_CONFIG_VALUE_0="https://github.com/linux-apfs/apfsprogs"
```

（注意：`--filter=blob:none` 的 partial clone 当不了这个源，必须完整 clone。）

### 3.5 sudo 密码与超时

APFS 卷的挂载/扫描 helper（`image/apfs_macos.py`）以 root 运行，Mac 上没有 TTY 时会用 `SUDO_ASKPASS` 的 osascript 弹窗。可以在 `/etc/sudoers.d/` 加（用 `sudo visudo -f` 校验）：

```
Defaults timestamp_timeout=120
```

（单位分钟；改完 sudoers 会让已有时间戳失效，会再弹一次。）本次两次弹窗分别在 07:36:59 和 07:43:30。

### 3.6 别把 `disk.img` 的 SHA-256 当成卡死

系统盘组装完会 `stable_digest(disk.img)` 对 355 GB 的逻辑盘做 SHA-256（实际 21 GB 稀疏），单核 95% 跑约 6 分钟，期间没有日志。`sample PID` 能看到在 `sha256_block_armv8` 里，等就行。

## 4. 构建命令

```sh
cd "$HOME/erhai-macos/onepluspad-2pro-macos"
python tools/build bundle --from-source \
  --inputs "$HOME/erhai-macos/inputs" --output "$HOME/erhai-macos/build-v014" \
  --layout android-macos --android-gib 128 --recipe "$HOME/erhai-macos/account.toml"
```

- 参数要和**已装系统**一致：布局 `android-macos`、`--android-gib 128`、同一个 recipe。
- 0.13.x → 0.14.0 用完整 bundle（不加 `--update-only`），因为版本升级的说明要求“构建完整安装包后 update”。
- 本次 0.14.0 的 update 预览里 System 卷 UUID 与 bundle 相同（`the macos partition is not written`），所以实际没有写 macos 分区；`--update-only` 是否足够本次没有验证。
- 整个首次构建（含前面失败重试）从 06:35 到 07:56，其中成功那轮 07:33–07:56（23 分钟，缓存已热）。阶段：XNU → RAM installer → Desktop（含系统盘组装与信任扫描）→ boot → Stage 0 → Install bundle。
- 产物：`build-v014/bundle-android-macos/`，`VERSION` 为 0.14.0，含 `disk.sparse`（22GB）、`BOOT.BIN`、`UniXNU.efi`、`installer.img`、`uefi-esp.img`、`esp.fat` 等。

## 5. 刷机（保留数据）

平板进 fastboot，`fastboot devices` 能看到序列号后：

```sh
# 1) 只读预览：先看清它要写什么
python tools/install update --serial SERIAL \
  --bundle "$HOME/erhai-macos/build-v014/bundle-android-macos" --work "$HOME/erhai-macos/update-work-v014"

# 2) 确认后执行
python tools/install update --serial SERIAL \
  --bundle "$HOME/erhai-macos/build-v014/bundle-android-macos" --work "$HOME/erhai-macos/update-work-v014" --execute
```

预览里这次出现的关键行：

```
Installed VERSION: … "version": "0.13.2"
Candidate VERSION: 0.14.0
Project image: af49… -> ebcf…
System: A1F403C5-…, this bundle's; the macos partition is not written
boot_a: re-hook required
Read-only update plan. Add --execute to apply updates; the Android partitions and the Data volume are untouched.
```

执行时它会：把旧 ESP 文件备份到 `--work/update-backup/<时间>/`；上传并替换 `EFI/DARWIN/BOOT.BIN`（旧版留作 `BOOT.PREV.BIN`）、`VERSION`、`EFI/UniXNU/UniXNU.efi`（旧版 `UniXNU.prev.efi`）；重新 hook 并写 `boot_a`；最后 `fastboot reboot`。结尾打印：

```
boot_a (Stage 0/UEFI) and ESP updated. The Data volume was not written.
```

**执行完别慌**：`fastboot reboot` 之后屏幕上可能短暂还在 fastboot（本次就是这样），等它自己启动即可，不要重复执行 update。

### 怎么确认升级成功

USB 调试串口（`/dev/cu.usbmodemERHAIDBG1`）会输出内核日志。`cat /dev/cu.usbmodemERHAIDBG1` 能看到：

```
Darwin Kernel Version 25.5.0: … onepluspad-2pro-macos-0.14.0
ERHAI-STATE uptime_s=57 WindowServer=1 loginwindow=1 Dock=1 Finder=1 SystemUIServer=1 … console_user=501
ERHAI-STATE uptime_s=99 …
ERHAI-STATE settled
```

看到 `ERHAI-STATE settled`、`WindowServer=1` 且 `console_user=501` 就是进桌面了。`fastboot devices` 此时为空。数据保留的旁证：预览说 macos 分区不写，执行日志说 Data volume 没写，console_user 仍是原来的 501。

## 6. 回滚与应急

- `--work/update-backup/<时间>/` 里是旧的 `BOOT.BIN`、`VERSION`、`UniXNU.efi`、`unixnu.toml`；ESP 上还保留 `BOOT.PREV.BIN` / `UniXNU.prev.efi`。
- 更新中断：用同一个 `--bundle` 和 `--work` 再跑一次 `tools/install update`（不加 --execute 先看预览，再加 --execute）。
- 不要用 `installer.img` 的“重装 macOS”——那会清空 macOS 数据。

## 7. 不要提交的东西

- `--inputs`、`--output` 构建产物（含 Apple 文件和本机账户数据）
- `--work`（备份，含原厂分区镜像）
- `account.toml`（明文密码）
