<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 构建

[English](BUILD.en.md)

本页写给开发者，讲构建的要求和输入、各个构建目标和它们的产物。只是想装到平板上的，按[安装、升级与恢复](INSTALL.md)做就够了；构建出错时的信息也在那里查。各部件为什么这样设计，见[架构](ARCHITECTURE.md)。

`tools/build` 在 x86_64 Linux 上运行，也支持在 Apple Silicon Mac 上以预构建模式独立构建，见 [在 Apple Silicon Mac 上构建](BUILD-MACOS.md)。在源码目录里执行。`--inputs` 和 `--output` 都要在源码目录之外：构建产物里有 Apple 和原厂的文件，不能进仓库。

## 两种构建方式

| | 预构建模式（`--prebuilt auto`） | 源码构建（不加 `--prebuilt`，或加 `--from-source`） |
| --- | --- | --- |
| 本地编译 | 不编译。启动固件、内核、驱动目标文件、用户态组件和 APFS 工具取自 Release 的预构建包 | 全部组件在本地编译 |
| 仍在本地做 | 从 Apple 下载系统文件，链接内核集合，组装系统盘，扫描生成信任缓存，打包启动载荷和安装包 | 同左 |
| 需要 | 见[构建用的电脑](INSTALL.md#构建用的电脑) | 另需 Docker、Xcode SDK、KDK 和编译工具，见[源码构建](#源码构建) |
| 输出目录空间 | 35 GiB | 75 GiB，另加 Docker 所在文件系统 8 GiB |

只有 `bundle` 目标接受 `--prebuilt` 和 `--from-source`；其他目标都从源码构建。

## 构建安装包

```sh
tools/build bundle --prebuilt auto --layout linux-macos \
  --inputs /path/to/inputs --output /path/to/build
```

`bundle` 依次运行：检查 → 取得预构建包（只在预构建模式）→ XNU 内核 → RAM 安装环境 → 桌面（内核集合、图形、系统盘、`BOOT.BIN`）→ Stage 0 → 打包。每一步打印一行 `==>`，最后打印 `Bundle: <路径>` 和一条预览安装的命令。安装包输出在 `--output` 下的 `bundle-<布局>`。

第一步之前，`bundle` 一次检查完主机程序和库、`/dev/kvm`、输出目录的剩余空间、当前模式需要的输入（源码构建还检查 Docker 和它所在文件系统的空间），有问题就全部列出后退出，什么都不构建。检查项的完整清单在 [`tools/build-support/preflight.py`](../tools/build-support/preflight.py)。

在跑过 `desktop` 的输出目录上再构建时，内核、驱动、固件、图形和系统盘按各自的输入核对后复用，系统盘大小和布局不符时重建；RAM 安装环境、启动镜像和安装包每次重新生成。构建产物还按内容哈希缓存在 `--inputs` 下的 `products/`，各输出目录共用，每类保留最近两份；`--inputs` 和 `--output` 在同一个文件系统上时，系统盘用硬链接缓存，不另占空间。

| 参数 | 说明 |
| --- | --- |
| `--layout` | 必填。`macos`、`android-macos`、`linux-macos` 或 `android-linux-macos`，决定系统盘大小和安装包里的启动文件 |
| `--disk-gib`、`--disk-sectors`、`--android-gib`、`--linux-gib` | 目标平板的容量和分区大小，见[容量与分区](#容量与分区) |
| `--prebuilt auto\|目录\|URL`、`--from-source` | 构建方式，见[预构建包](#预构建包) |
| `--recipe` | 账户设置和额外文件，见[自定义账户与文件](#自定义账户与文件) |
| `--update-only` | 只打包 `tools/install update` 用到的文件，输出 `update-<布局>`，不含系统盘和整盘 ESP |
| `--esp-files` | 一个目录，按相对路径放进每台平板都相同的 ESP 文件。传感器校准包和身份文件由安装器按平板生成，不要放在这里，否则所有平板都会用同一台的校准 |
| `--cryptex-in-system` | 把 OS cryptex 铺进 System 卷，而不是放进 Preboot；会改动 Apple 的 System 卷，默认不用 |
| `--development` | 开发构建，见[开发构建](#开发构建)。不能和 `--prebuilt` 同用 |
| `--dry-run` | 做完检查后只列出将执行的命令，以及系统盘会复用还是重建 |

安装包可能很大，含有 Apple 文件和本次构建的账户数据，留在本地。

### 容量与分区

系统盘的大小由布局和目标平板的分区算出，所以构建时要知道平板的容量：

- `--disk-gib 256` 或 `512`（默认 512）选标准容量；容量不标准时用 `--disk-sectors` 给出平板 GPT 的总扇区数（4096 字节一扇区），它优先于 `--disk-gib`；
- `--android-gib`：Android `userdata` 的大小，至少 16，默认 16；
- `--linux-gib`：Linux 两个分区的总大小，至少 68，其中 `linux_rootfs` 固定 60；默认把 `userdata` 之后的空间在 Linux 和 macOS 之间对半分（相差不超过 8 MiB）。

安装器从平板读取实际容量，不接受 `--disk-gib` 和 `--disk-sectors`；用了 `--android-gib`、`--linux-gib` 的，安装时要传同样的值。各布局的分区大小见[构建安装包](INSTALL.md#构建安装包)。

`macos` 分区里放的是系统盘的“存储”：一个头块、一张每页一位的位图，再是各页（格式见[架构](ARCHITECTURE.md#系统盘)）。设系统盘 `N = ceil(系统盘字节数 / 4096)` 页，`macos` 分区至少要 `4096 × (1 + ceil(N / 32768) + N)` 字节；构建按分区大小取能放下的最大系统盘，向下取整到 MiB。512 GB 时，`macos` 和 `android-macos` 的系统盘是 453578 MiB，`linux-macos` 和 `android-linux-macos` 是 226273 MiB。不连平板也可以查：

```sh
python3 tools/installer-pack --print-disk-size-mib --layout linux-macos
```

### 自定义账户与文件

`--recipe /path/to/recipe.toml` 指定一个 TOML 文件，`bundle`、`desktop` 和 `volumes` 都接受。**只要给了 recipe，默认的账户设置就整个不用了**：recipe 的 `[settings]` 里没写的项不会从默认值补上，只写 `[[file]]` 会得到一个没有账户、要走设置助理的系统。

默认设置相当于：

```toml
[settings]
user = "erhai"
password = "yzddmr6"
auto_login = true
accessibility_keyboard = true
skip_setup = true
```

| `[settings]` 的键 | 含义 |
| --- | --- |
| `user`、`password` | 本地管理员账户的短名（小写字母开头，只含小写字母、数字和下划线）和密码，UID 501 |
| `auto_login` | 开机自动登录这个账户 |
| `accessibility_keyboard` | 打开辅助功能键盘，取下键盘盖时可以在屏幕上打字 |
| `skip_setup` | 跳过设置助理；有 `user` 时默认为是 |
| `language`、`locale` | 系统语言和区域，默认 `zh-Hans` 和 `zh_CN`；`language = "en"` 时区域默认 `en_US`，其他语言要同时写 `locale` |
| `time_zone` | 时区，例如 `Europe/Berlin`；区域是 `CN` 时默认 `Asia/Shanghai`，否则不设 |

**Wi‑Fi 国家码跟着 `locale` 走**：构建时取 `locale` 的地区部分作为 Wi‑Fi 的监管国家码（默认 `CN`），写进启动参数 `sm8750-wifi-country`。装好后在系统设置里改地区不影响它。在别的国家使用时，在 recipe 里写对应的 `locale`。

每个 `[[file]]` 把一个本地文件放进系统盘或项目映像：

| 键 | 含义 |
| --- | --- |
| `source` | 本地文件，相对路径从 recipe 所在目录算 |
| `path` | 放到哪里，不带开头的 `/` |
| `volume` | `Data`（系统盘的数据卷，一般用这个）或 `Project`（只读的项目映像，路径要在[项目映像](ARCHITECTURE.md#项目映像)的目录里） |
| `mode` | 权限，例如 `0o755`；不写时取源文件的权限 |
| `uid`、`gid` | 属主，默认 0 |

一个英文、德国时区的例子：

```toml
[settings]
user = "alice"
password = "change-me"
auto_login = true
accessibility_keyboard = true
language = "en"
locale = "en_DE"
time_zone = "Europe/Berlin"

[[file]]
source = "files/motd"
path = "private/etc/motd"
volume = "Data"
mode = 0o644
```

recipe 和构建输出里有密码等账户数据，留在自己的电脑上。

### 预构建包

`--prebuilt` 的值：

- `auto`：从 `https://github.com/yzddmr6/onepluspad-2pro-macos/releases/download/v<VERSION>/` 下载，`<VERSION>` 是源码根目录 `VERSION` 的内容。设置环境变量 `ERHAI_PREBUILT_URL` 可以换成别的地址（例如镜像站），文件名不变；
- 一个 URL：从这个地址下载同样的文件；
- 一个本地目录：直接使用其中的文件。

预构建包由六个文件组成，都是 Release 的附件：

| 文件 | 内容 |
| --- | --- |
| `erhai-prebuilt-boot.tar.zst` | Stage 0、板级 UEFI、UniXNU 启动菜单、`Ext4Dxe.efi`、RAM 安装环境和启动镜像要用的设备树 |
| `erhai-prebuilt-userland.tar.zst` | 图形驱动、命令行工具、Wi‑Fi 服务和自动旋转等用户态组件（不含原厂固件） |
| `erhai-prebuilt-kernel.tar.zst` | 自编的 XNU 内核和本项目各驱动未链接的目标文件 |
| `erhai-prebuilt-host-tools.tar.zst` | 静态链接的 APFS 工具和 APFS 内核模块，供组装系统盘的辅助虚拟机使用 |
| `prebuilt-manifest.json` | 版本、构建容器和每个组件的版本标识 |
| `PREBUILT-SHA256SUMS` | 上面五个文件的 SHA-256 |

GitHub 访问慢时，可以手动下载这六个文件放进一个目录，用 `--prebuilt /path/to/dir`。`auto` 和 URL 下载的文件缓存在 `--inputs` 下的 `prebuilt/v<版本>/`，再次构建不重新下载。

使用前的核对：

1. `PREBUILT-SHA256SUMS` 必须正好列出另外五个文件，每个文件的 SHA-256 都要一致；
2. 合规检查：归档里不能有 Apple 的文件、链接后的内核集合、`BOOT.BIN`、系统盘、原厂固件、开发调试程序或设备校准文件，内核里不能有 Apple 编译器运行库的痕迹；
3. `prebuilt-manifest.json` 的版本必须等于本地的 `VERSION`，构建容器和每个组件的版本标识必须等于从本地源码算出的值。任何一项不同就报 `Prebuilt release does not match this repository checkout` 并停止。

这些核对能发现文件损坏、下错版本和源码被改过，但不能证明文件是谁做的：校验和与归档来自同一个 Release，没有单独的签名。信任预构建包，就是信任这个仓库的 Release。不想信任时用源码构建。

Apple 的文件始终在本地处理：系统文件由构建从 Apple 的服务器下载并核对锁文件里的 SHA-256；内核集合的链接、系统盘的组装、信任缓存的生成和安装包的打包都在本地完成。

维护者在完成源码构建的输出目录上生成预构建包：

```sh
tools/build prebuilt --inputs /path/to/inputs --output /path/to/build --dist /path/to/dist
```

它补齐缺少的产物，写出上面六个文件，最后运行同一个合规检查。

## 源码构建

### 主机要求

在[构建用的电脑](INSTALL.md#构建用的电脑)的要求之外，还需要：

- Docker，当前用户能使用（在 `docker` 组里）。编译器都在构建容器 `erhai-macos-build` 里运行。它是普通的非特权容器，CPU 限额按主机可用核数设置；设置 `ERHAI_PULL_IMAGE=1` 时从 GHCR 拉取锁定的镜像，否则用 `tools/build-support/Dockerfile` 在本地构建；
- 编译工具：Ubuntu 24.04 上运行 `sudo apt install git patch tar cpio dpkg zstd file make gcc libc6-dev gcc-13 busybox-static qemu-system-x86 mtools libelf1t64 python3-cryptography liblzfse1 docker.io`；
- 空间：输出目录 75 GiB，Docker 所在的文件系统 8 GiB，`--inputs` 里的 SDK 和 KDK 另算。

并行度默认是主机可用的 CPU 核数，用环境变量 `ERHAI_BUILD_JOBS` 可以改。

### 输入

随仓提供的原厂固件在 `firmware/vendor/erhai/`：C.34 的 UEFI 配置、四个 Adreno 固件、六个 WCN7860 文件、NT36536 触控固件和 Iris VPU 视频固件。构建直接读取并核对它们。原厂分区、成员路径和 SHA-256 见[固件清单](../pins/vendor-firmware.lock.toml)。另有一些固件不打包，由驱动在平板上从原厂分区读取：ADSP 固件来自 `modem_a`（读不到时用 `modem_b`），蓝牙固件来自 `bluetooth_a`；传感器校准由安装器从 `persist` 读取后为每台平板生成。

其余输入放在 `--inputs` 指定的目录，缺少的固定依赖由构建按需下载。版本、URL、文件名和 SHA-256 见 `pins/kernel-build.lock.toml`、`pins/apple.lock.toml` 和 `pins/firmware.lock.toml`。

| `--inputs` 里的路径 | 来源和用途 |
| --- | --- |
| `iPhoneOS26.5.sdk/` | 源码构建需要。Xcode 26.5 的 iPhoneOS SDK，供 XNU 使用。用 `tools/apple-sdk` 从 `.xip` 取出（见[下文](#在-linux-上取得-apple-sdk)） |
| `MacOSX26.1.sdk/` | 源码构建需要。Xcode 26.1 的 macOS SDK，供内核扩展和桌面程序使用。用 `tools/apple-sdk` 取出；从 Mac 复制时复制 SDK 目录的内容并保留其中的符号链接 |
| `Kernel_Debug_Kit_26.5.2_build_25F84.dmg` | 源码构建需要。Apple Developer Downloads 的同版 KDK（需要登录），`.dmg` 原样放在这里；构建直接读取它并核对 SHA-256 |
| `apple/<构建号>/<文件名>` | 可选，从锁文件指定的 IPSW 提取的成员。内核集合用 `26C62/kernelcache.release.mac17j`。Apple 的下载地址失效时，在这里放 26C62 的三个系统镜像（明文名见锁文件）、静态信任缓存和 System、App 信任缓存 |
| `ubuntu-pad2pro-v1.0.1-setup-boot.img` | 可选，锁定的一加 Ubuntu 发布版 setup boot 镜像。RAM 安装环境用其中的 Linux 内核和设备树，启动镜像用其中的设备树；都核对 SHA-256 |

SDK 只按锁文件里 `settings_sha256` 核对 `SDKSettings.json`，不核对整个 SDK。

离线构建时，把其余锁定文件按 `filename` 放进输入目录。可选的 Git 缓存放在 `git/` 下，名称为 `builder`、`xnu`、`refer-libdispatch`、`refer-libplatform`、`refer-AvailabilityVersions`、`ArmCpu`、`ArmDTPlatform`、`mesa` 和 `metal2vulkan`；`git/uefi/` 是 UEFI 源码及按固件锁文件路径检出的子模块。辅助虚拟机的三个 Ubuntu 包（`pins/image-tools.lock.toml` 的 `guest.debs`）和 APFS 工具源码（`apfsprogs-1bd1c1c2.tar.gz`、`linux-apfs-rw-03187127.tar.gz`）也可以按原名放进输入目录。

### 在 Linux 上取得 Apple SDK

从 Apple Developer Downloads 下载 Xcode 26.5 和 Xcode 26.1 的 `.xip`（链接见 `pins/kernel-build.lock.toml`，需要登录），用一条命令取出：

```sh
tools/apple-sdk --inputs /path/to/inputs Xcode_26.5_Apple_silicon.xip Xcode_26.1_Apple_silicon.xip
```

工具并行解压 `.xip` 里的 pbzx 流，直接读取其中的 cpio 归档，只留下 `iPhoneOS*.sdk` 和 `MacOSX*.sdk`，`SDKSettings.json` 的 SHA-256 与锁文件一致才放进输入目录；版本不对的 SDK 报告后丢弃，已就位的跳过。之后不再需要 Xcode 归档。Command Line Tools 的 `.pkg` 是同样的结构，也能这样读取。

### 复用 Apple 加密镜像

把锁文件指定的 `.dmg.aea` 放在 `inputs/apple/<构建号>/`。已有对应的 Apple FCS PEM 时，放进 `inputs/apple/<构建号>/keys/<完整 .aea 文件名>.fcs.pem`。构建核对密文和密钥摘要，在输出目录解密；没有本地密钥时从 Apple 获取。已解密的镜像也可以按锁文件的明文名放在同一目录。[Apple 成员及摘要](../pins/apple.lock.toml)

### 复原随仓的原厂固件

常规构建不需要这一步。下面的命令在单独的输入目录里，从平板的 Ubuntu 复原随仓的 C.34 UEFI 配置和四个 Adreno 固件，供比对或维护：

```sh
python3 tools/stock-inputs.py --ssh user@tablet --inputs /path/to/inputs
```

平板上要有 Python 3、`lsblk` 和 SSH 访问，压缩的固件用平板上的 `zstd` 解包。SSH 账户要能读取活动的 UEFI 分区；直接读取权限不够时，工具尝试 `sudo -n cat`，必要时用只读的 `sudo -n blkid -p` 查询分区属性；输出都留在构建主机上。工具从内核命令行、bootconfig 和设备树核对活动槽，引导器省略槽号时按两个 boot 分区的 GPT 活动位和不可启动位识别，再从对应的 `uefi_a` 或 `uefi_b` 提取 `SecParti.cfg`。GPU 固件从 `/usr/lib/firmware/qcom` 读取，包括 `sm8750/erhai` 下这个型号签名的 ZAP；通用 Linux 固件即使同名，内容也可能和 C.34 不同。

## 开发者目标

`tools/build <目标> --inputs /path/to/inputs --output /path/to/build`。`bundle` 依次调用下面的目标；单独修改或排查其中一步时可以手动运行。

| 目标 | 产物 |
| --- | --- |
| `kernel` | 打过补丁的 arm64e XNU：`builder/out/k27/kernel.macho` |
| `kernel-update` | 只追加了实现改动的 XNU 补丁时，快进派生树并增量编译改到的内核对象 |
| `collection` | 内核集合 `kernelcollection.bin`（加 `--persistent-data` 时为 `kernelcollection-persistent.bin`） |
| `firmware` | 带 DarwinBoot 的板级 UEFI `erhai.fd`；加 `--esp` 时为从 ESP 启动菜单的 `erhai-esp.fd`，另有 `UniXNU.efi` 和 `Ext4Dxe.efi` |
| `stage0` | `stage0.bin` |
| `boot` | 启动镜像；不带系统盘时是诊断内核启动 |
| `volumes` | 系统盘和项目映像 |
| `desktop` | 完整桌面：图形、工具、系统盘、内核集合和启动载荷 |
| `metal`、`turnip-source`、`turnip`、`graphics` | 图形用户态 |
| `utilities`、`wifi`、`rotate`、`torch`、`dp`、`camera` | 单独的用户态组件或驱动组，用于调试 |
| `prebuilt` | 预构建包，见[预构建包](#预构建包) |

更换工具链、内核头文件、图形源码或 recipe 时，用新的输出目录。

### 完整桌面

```sh
tools/build desktop --inputs /path/to/inputs --output /path/to/build --esp --persistent-data \
  --reset-after 0 --layout linux-macos
```

`desktop` 必须加 `--persistent-data`：系统盘从 `macos` 分区上的存储读写。`--esp` 让启动镜像从 ESP 读取 `BOOT.BIN`；`--reset-after 0` 关闭定时复位、打开启动守卫，安装包里的系统就这样构建（不加时默认 300 秒后复位，用于试验）。`--layout` 按布局算出系统盘大小，也可以不给布局而用 `--disk-size-mib`（默认 102400）。

产物：

- `BOOT.BIN`：内核集合、Apple 设备树、系统盘的空种子、项目映像和信任缓存；
- `boot-esp-persistent.img`：从 ESP 加载 `BOOT.BIN` 的启动镜像（BootShim、板级 UEFI 和设备树）；
- `desktop/volumes/disk.img`：系统盘，以“存储”的形式写进 `macos` 分区；
- `desktop/volumes/scratch-disk.img`：同样大小的空种子，只说明系统盘的大小，内容都在存储里；
- `desktop/volumes/scratch-project.img`：项目映像。

桌面构建先完成 bundle 元数据、签名和 recipe 文件，再组装系统盘，最后只读扫描系统盘的 System、Preboot、Data 卷和项目映像里的所有 Mach-O，生成信任缓存。打包时逐项核对启动载荷里的信任缓存，缺项会列出路径并让构建失败；任何没有签名的 arm64 用户程序都会让构建失败。`inventory.json` 保存扫描清单；`non-user-executable.json` 单列没有用户态 CodeDirectory 的 GPU 着色器、内核和未被选中的 x86 切片。系统盘装好后如果另行替换了程序，要按替换后的内容重新生成信任缓存。

### 内核、固件和启动镜像

```sh
tools/build boot --inputs /path/to/inputs --output /path/to/build
```

它构建 XNU，链接 ArmCpu、ArmDTPlatform，编译原生驱动，经 `tools/build-support/kc/` 的链接器生成内核集合，再编入带 DarwinBoot 的板级 UEFI，产物 `boot.img` 是临时启动用的 Android v2 镜像。打包已有的桌面时加 `--persistent-data --data-seed /path/to/scratch-disk.img --project-image /path/to/scratch-project.img --trust-cache /path/to/graphics.trustcache --root-image /path/to/disk.img`，这几样必须互相匹配；`desktop` 会自动生成匹配的一套。

启动参数的默认值写在 [`tools/build`](../tools/build) 里。命令行超过 896 字节时，`tools/boot-build-kc.py` 把放不下的参数写进 Apple 设备树的 `/chosen/erhai-boot-args`，由 XNU 合并进 4096 字节的参数缓冲区。

### 临时启动一个构建

在已装好的平板上试一个构建、不改 ESP：把 `BOOT.BIN` 和启动它的 `UniXNU.efi` 一起放进只供 `fastboot boot` 用的镜像（不封装 AVB，最大 240 MiB）。这次启动只从 ESP 读本机身份和菜单，复位后平板回到已装的系统。

```sh
python3 tools/boot-hook.py --no-android --stage0 /path/to/build/stage0.bin \
  --uefi /path/to/build/boot-esp-persistent.img \
  --bundle /path/to/build/BOOT.BIN --boot-manager /path/to/build/UniXNU.efi -o /path/to/ram.img
```

```sh
fastboot -s SERIAL boot /path/to/ram.img
```

### APFS 系统卷

```sh
tools/build volumes --inputs /path/to/inputs --output /path/to/build --layout linux-macos
```

主机不能直接写 APFS，所以卷内的文件在一次性的 Linux 辅助虚拟机里写：构建从锁定的 Ubuntu 快照取辅助虚拟机的内核和头文件（三个包，约 31.5 MiB），编译 APFS 模块（预构建模式直接用预构建包里的模块），用 QEMU/KVM 启动它。容器布局、扩容、加卷和入组由 `image/system_disk.py` 直接改映像文件；卷内写文件只经过 `image/apfs_vm.py` 的 `volume_job`。

产物：`volumes/disk.img`（系统盘）、`volumes/disk.json`（两个容器的位置和各卷）、`volumes/scratch-disk.img`（空种子）、`volumes/scratch-project.img`（项目映像）和 `volumes/apple.trustcache`（Apple 的信任缓存）。

### 图形用户态

```sh
tools/build graphics --inputs /path/to/inputs --output /path/to/build
```

`metal` 编译仓内的 Metal 前端和桥接源码（`userland/metal/NativeMetal`）及插件入口（`userland/metal/macOS-DroidVM`），按 `userland/metal/patches/series` 给锁定的 metal2vulkan 打补丁，生成前端、插件入口、错误报告模块和 arm64e Rust 静态桥接库。在线构建从 Rust 官方源取得固定日期的 nightly，按 Cargo.lock 获取 crates；离线时提供 `git/metal2vulkan`、标准的 `rustup/` 和 `cargo/` 缓存。

`turnip-source` 取锁定的上游 Mesa（`pins/kernel-build.lock.toml` 的 `[mesa]`），按 `userland/turnip/patches/series` 的顺序打补丁，再准备原生驱动的 ABI 头文件，输出在 `turnip/mesa` 和 `turnip/abi`；可以提供 `git/mesa` 作本地镜像。`turnip`、`graphics`、`utilities` 和 `rotate` 都在构建容器里用 `ld64` 和 `apple-libtapi` 链接 arm64e Mach-O，用 `rcodesign` 签名。

#### 导出 A830 内置着色器包

在构建主机上运行下面的命令。平板要在 macOS 里，并有能加载 arm64e 驱动的 Python 3。先构建 `turnip` 取得源标识，再从 `graphics` 取已签名的动态库；这两步和最后的重建用同一份源码、输入和构建镜像。

```sh
unset TU_BUILTIN_PACK
out=/path/to/build
inputs=/path/to/inputs
tools/build turnip --inputs "$inputs" --output "$out"
tools/build graphics --inputs "$inputs" --output "$out"
ssh user@tablet 'mkdir -p turnip-export'
scp tools/erhai-turnip-export "$out/turnip/tu-builtin-source-id" \
    "$out/graphics/NativeAdrenoMetal.bundle/Contents/MacOS/libvulkan_freedreno.dylib" \
    user@tablet:turnip-export/
ssh user@tablet 'cd turnip-export && python3 erhai-turnip-export ./libvulkan_freedreno.dylib builtins.pack'
scp user@tablet:turnip-export/builtins.pack "$out/builtins.pack"
TU_BUILTIN_PACK="$out/builtins.pack" tools/build graphics --inputs "$inputs" --output "$out"
```

导出工具用指定的驱动创建 Vulkan 设备，让驱动导出并校验着色器包，再把包内的源标识和动态库旁的 `tu-builtin-source-id` 对照，一致才写出文件。退出码：成功 0，参数错误 2，其他失败 1。`TU_BUILTIN_PACK` 不能和预构建模式同用。

### 内核源码

```sh
python3 tools/xnu-tree sync /path/to/xnu
```

内核锁文件确定 Apple 的提交，补丁按主题命名，顺序只看 `series`。已有 XNU 检出时加 `--reference /path/to/xnu-git` 复用。在生成的树里修改并提交后，运行 `python3 tools/xnu-tree export /path/to/xnu`，按提交主题导出补丁并更新 `series`。只追加实现改动时，运行 `tools/build kernel-update` 增量编译，再运行 `boot` 或 `desktop` 重新链接内核集合。

### 分步打包

RAM 安装环境：

```sh
python3 tools/installer-build --inputs /path/to/inputs --output /path/to/ram-installer
```

输出 `installer.img`、`initramfs.cpio.gz`、`initramfs.list`、`root/init` 和 `build.json`。它用锁定的一加 Ubuntu 发布版的 Linux 内核和设备树，加上锁定的 BusyBox 和发行版 `sgdisk`（见 `pins/installer.lock.toml`）；`boot/installer/socinfo.ko` 是同一发布的内核模块，换内核时一起换。`--session-seconds` 调整空闲退出的时间（默认 900 秒）。

安装包：

```sh
python3 tools/installer-pack \
  --installer-image /path/to/ram-installer/installer.img \
  --disk /path/to/build/desktop/volumes/disk.img --payload /path/to/build/BOOT.BIN \
  --stage0 /path/to/build/stage0.bin --uefi-esp /path/to/build/boot-esp-persistent.img \
  --esp-files /path/to/esp-files \
  --layout linux-macos --version "$(cat VERSION)" --output /path/to/bundle
```

`--esp-files` 要包含 `EFI/UniXNU/UniXNU.efi`（含 Linux 的布局还有 `Ext4Dxe.efi`）。`disk.img` 的大小和 `BOOT.BIN` 里空种子的大小都必须等于这个布局的系统盘大小，打包器逐项核对；容量参数和 `tools/build` 相同。安装包里有：

- `disk.sparse`：覆盖整个 `macos` 分区的 Android sparse 镜像，头块清零，含位图和每个有数据的页；
- `disk-header.sparse`：只写头块，安装器最后刷它；
- `esp.fat`：1 GiB 的 FAT ESP，安装时按实际位置修正后转成 sparse；
- `BOOT.BIN`、`VERSION`、`stage0.bin`、`uefi-esp.img`、`UniXNU.efi`、`unixnu.toml`（含 Linux 时还有 `Ext4Dxe.efi`）、`installer.img`；
- `install.json`：格式版本 2，记录每个文件的大小和 SHA-256。

`VERSION` 记录版本、系统盘大小、系统的程序标识（`root_code_sha256`）和输入标识（`root_inputs_sha256`），`update` 据此判断能不能升级。

### 通过 USB NCM 向平板传文件

默认启动参数 `sm8750-usb-net=1` 打开 USB 网卡：平板一侧的 MAC 是 `02:50:49:41:4e:02`，电脑一侧是 `02:50:49:41:4e:03`。在 Linux 电脑上给这个接口加一个临时的 IPv6 链路本地地址，并在上面提供文件：

```sh
ncm=$(ip -o link | awk '/link\/ether 02:50:49:41:4e:03 / {gsub(/:$/, "", $2); print $2; exit}')
test -n "$ncm" || exit 1
managed=$(LC_ALL=C nmcli -g GENERAL.NM-MANAGED device show "$ncm" 2>/dev/null) || managed=no
if [ "$managed" = yes ]; then sudo nmcli device set "$ncm" managed no || exit 1; fi
sudo ip link set "$ncm" up && sudo ip -6 addr add fe80::1/64 dev "$ncm" nodad || exit 1
python3 -m http.server 8765 --bind "fe80::1%$ncm" --directory /path/to/files
```

macOS 会自动配置链路本地地址。在平板上按 MAC 找到接口并下载：

```sh
ncm=$(/sbin/ifconfig -a | awk '/^[^[:space:]]/ {n=$1; sub(/:$/, "", n)} /ether 02:50:49:41:4e:02/ {print n; exit}')
test -n "$ncm" || exit 1
/usr/bin/curl --noproxy '*' --interface "$ncm" -fS "http://[fe80::1%25${ncm}]:8765/file.tar" -o /private/tmp/file.tar
```

传完后在 Linux 电脑上按 Ctrl-C 停止服务，在同一个终端里删掉临时地址，并恢复 NetworkManager 原来的管理状态：

```sh
sudo ip -6 addr del fe80::1/64 dev "$ncm"
if [ "$managed" = yes ]; then sudo nmcli device set "$ncm" managed yes; fi
```

### 开发构建

`--development` 只能用于源码构建的 `boot`、`desktop` 和 `bundle`。它额外打开无认证的 USB root shell 和远程 HID、触控、键盘注入，并打入 `erhai-bt-probe`，只用于调试测试机；日常使用的平板不要打开，边界见[安全说明](../SECURITY.md)。

开发构建的 `boot` 和 `desktop` 还接受 `--boot-arg NAME[=VALUE]`（可重复），追加一个内核启动参数，或替换同名的默认值。例如 `--boot-arg sm8750-video-vt=0` 让视频回到软件解码。

### 版本标识

项目版本只从源码根目录的 `VERSION` 读取，提交号在构建时读取 Git HEAD；从没有 `.git` 的源码压缩包构建也可以。XNU、内核集合、相机应用和系统盘共用这个来源，在平板上怎么查看见[怎么看版本](FAQ.md#怎么看版本)。

各驱动 JSON 描述文件的 `copyright` 字段是必填的，构建据此写 bundle 的版权；相机使用 `APP_CONFIG` 中的同名字段。纯原创组件写空字符串，构建追加项目版权；缺字段或不是字符串时构建失败。

## 检查

`tools/pr-check` 是改动的唯一门槛：贡献者、CI 和发版运行同一条命令（见[贡献指南](../CONTRIBUTING.md#提交前自审)）。它运行的主机测试另需 `tests/host-tests.toml` 开头列出的工具（`sudo apt install rustup llvm mesa-vulkan-drivers libssl-dev libfdt-dev gcc-aarch64-linux-gnu meson ninja-build bison flex python3-mako python3-yaml python3-packaging zlib1g-dev pkgconf`，再运行 `rustup default stable`）；`pins/` 中锁定的输入由它自行取得。

离线回归不触碰设备：

```sh
python3 tests/installer/test_install.py --logs /path/to/private-test-logs -v
python3 tests/installer/test_transport.py -v
```

第一条还可用 `--recorded-gpt /path/to/private-gpt-capture.txt` 输入同机 `sgdisk --print`、`--info` 和 `lsblk` 读数；源码夹具仅保留通用几何，真实设备 GUID 留在本地日志。
