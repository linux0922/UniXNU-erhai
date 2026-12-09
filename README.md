# UniXNU-erhai · OnePlus Pad 2 Pro

面向一加平板 2 Pro（OPD2413，代号 erhai，SM8750 平台）的 iPadOS / XNU 移植项目。本 fork 继续完善全程 USB 供盘、原生触控和板级驱动，欢迎同型号设备的使用者和开发者一起复现问题、提交日志和修复。

## 快速开始 · 从源码构建桌面镜像

1. **准备 RAM Data 和设备材料。** 在 macOS 生成 APFS RAM Data，把 `data.dbrdisk` 和 `seed.json` 一起带到 Linux 或 WSL。准备 OPD2413 的原厂 `uefi_a.img`、`setup-boot.img`、内存映射、触控固件和本机设备参数。构建脚本可从 Apple 官方下载所需的 iPadOS 17.7.11（21H461）组件。 [首次安装材料](docs/BUILD.md#first-install-desktop-inputs)
2. **配置 Linux 或 WSL 构建环境。** 安装 UniXNU 工具链和 EDK2 BaseTools，按指南创建本地 `install.toml`，填入材料路径，并在当前终端设置 `UNIXNU_UNIQUE_CHIP_ID`。GPU 插件可由已登录的 GitHub CLI 从 Actions 获取，也可以用本机解包好的产物。 [工具链与配置示例](docs/BUILD.md#one-command-desktop-build)
3. **预检并构建。** 在仓库根目录执行，把下面的配置路径换成你的实际路径。

```bash
git clone https://github.com/linux0922/UniXNU-erhai.git
cd UniXNU-erhai
python3 scripts/build-desktop-first-install.py --config /path/to/install.toml --check
python3 scripts/build-desktop-first-install.py --config /path/to/install.toml
```

输出目录中的 `install/userdata.ext4` 是本地系统卷镜像，`erhai-desktop-candidate.img` 是启动候选。构建结束会做离线结构校验。请按安装指南准备设备，再用 Fastboot 临时启动，实测桌面、触控和亮度。默认配置关闭 Wi‑Fi 实验探针。 [安装与启动指南](docs/INSTALL.md)

## 当前状态（2026-12-05）

本地 UFS 系统卷已能在 OPD2413 上进入桌面：A830 GPU 参与桌面合成与画面输出，触控、实体按键和原生亮度滑块可用。逐层验收状态和实机证据见 [docs/STATUS.md](docs/STATUS.md)；构建路径、必须由使用者自备的输入和已知失败形态见 [docs/BUILD.md](docs/BUILD.md)。给自动化代理的入口是 [AGENTS.md](AGENTS.md)（先跑 `tools/build doctor`）。

驱动与显示源码已在 `drivers/Adreno830/`、`drivers/NativeMobileDisplay/`，工具在 `tools/`。A830 驱动归档与内核现在都能在 Linux 上从本仓库源码构建；把它们接进 `board.toml` 组件、让 `unixnu build kernel` 走同一套源码，仍是集成工作。

12 月 5 日实测的本地镜像（`46f277ac…`）可进入 GPU 桌面。12 月 3 日的 Wi-Fi 诊断镜像（`wifi-uiwait`）同样进入设置，并完成 WCN7860 枚举和 MHI 寄存器读回。联网和 BHI 候选仍待实机验证。

有本机参考镜像时，也可按 [镜像复现指南](docs/REPRODUCE.md) 使用 `python3 tools/build reproduce --base ./erhai-repro-gpu.img`。各候选能否进入桌面以 [实测状态](docs/STATUS.md) 为准。

## 分阶段构建

系统卷由使用者从自己的 IPSW 生成。驱动可以从源码编译，重链内核需要准备树及配套对象。准备树提供的链接参数和对象清单可以替代原始链接配方。

```bash
tools/build doctor          # 先看这台机器缺什么，缺项直接点名
tools/build inputs          # 拉取锁定版本的第三方树
tools/build tree            # 准备 UniXNU 源码树（较慢，每棵树一次）
tools/build a830            # 从源码编 libErhaiS9Metal639.a（零参数）
tools/build adt --root-uuid <根卷 UUID> --unique-chip-id <本机 chip id>   # 访客 ADT
tools/build toml            # unixnu.toml，参数取自 board.toml
tools/build image --base <镜像> \
    --display-archive <libErhaiPresentDisplay.late.a> \
    --out out/erhai.img --against <已实机验收的镜像>   # 构建完自动给离线判定
```

手里没有可用的 donor 镜像也能开始：镜像容器的卷结构由仓库自带的空卷骨架提供，`tools/build image` 不带
`--base` 时只产内核 payload，再由 `tools/build container --skeleton` 连同固件、DTB 和各零件组装成镜像。
空卷骨架省去了完整 donor 镜像。还需准备 IPSW 生成的本机输入、GPU addon、信任清单，以及构建所需的引导与内核链接材料。两种组装路径见 [docs/BUILD.md](docs/BUILD.md#assembling-a-container-from-parts)。

2026-12-03 在 Linux 构建机上按这条无镜像路径跑通了整链：`inputs` → `a830` → `display` → `image`（不带
`--base`）→ `adt`/`toml` → `container --skeleton`，合计约 50 秒，产出 20,803,584 字节镜像，离线判定
`structural checks passed`（逐零件与实机镜像对照）。12 月 5 日上机测试的同内核镜像停在内核展开阶段。

| 阶段 | 状态 | 说明 |
| --- | --- | --- |
| 内核 | ✅ 一条命令 | 从 `drivers/` 编译 A830 驱动、Wi-Fi/PCIe 平台层，重链并预链接 |
| 输入拉取 | ✅ | 按 `baseline/PIN` 取基线树与 Pagani 参考，带 `inputs` 指纹 |
| 系统卷 | ✅ | `scripts/prepare-gpu-ufs.py` 从你自己的 IPSW 生成 |
| UEFI 前缀 | ✅ 一条命令 | `tools/build uefi`；需 EDK2 树、编译好的 BaseTools、nasm 与 pytool 依赖 |
| 镜像容器 | ✅ 结构自带 | `tools/build container --skeleton baseline/container/fat16-140m.bin.gz` 不需要已有镜像；GPU addon 用 `scripts/build-erhai-s9-userspace.py` 在 macOS 上生成，信任清单用你自己的私钥签 |
| A830 归档 | ✅ 一条命令 | `tools/build a830` 从源码编 49 个成员，4 个无源码的成员放在 `baseline/prebuilt/` 并注明来源 |
| 显示归档 | ✅ 一条命令 | `tools/build display` 从仓库源码编 3 个成员，ABI 绑定取自准备树里的审计产物 |
| Metal 插件 | ⚠️ 需 macOS | addon 需要 iPhoneOS SDK 签名 |

装好镜像后的启动、判据与失败处理见 [docs/INSTALL.md](docs/INSTALL.md)，逐项变更见 [CHANGELOG.md](CHANGELOG.md)；每个阶段缺什么，`tools/build doctor` 会直接列出来，不会假装能编。

现在能一条命令做完的：

| 命令 | 产出 |
| --- | --- |
| `tools/build a830` | `libErhaiS9Metal639.a`（49 个成员现编，4 个来自 `baseline/prebuilt/`） |
| `tools/build display` | `libErhaiPresentDisplay.late.a`（3 个成员现编，1 个由审计产物汇编） |
| `tools/build dtb` | 两份 DTB：固件用的 `9201ea6c…`，镜像用的 `3e9a29d8…`（含 `splash_region` 预留） |
| `tools/build adt` | `kernel.macho.adt`：8 核、3 GiB 窗口、sRGB、GpuAddon 区；需本机 chip id 与根卷 UUID |
| `tools/build toml` | `unixnu.toml`：由 `board.toml` 的启动参数生成，与实测镜像逐参数一致 |
| `tools/build uefi` | `recovery-high-ram.fd`（2,785,280 字节的前缀卷） |
| `tools/build container` | 从零件组装启动镜像；有 donor 就沿用它的卷结构，没有就用仓库自带的空卷骨架 |
| `tools/build image` | 编译内核、打包镜像，并自动跑一次离线判定 |
| `tools/verify-build IMG --against 基线` | 零件、DTB、启动参数、内核符号四项检查 |

## 为什么没有预编译镜像

iPadOS 的系统卷与 Apple 组件只能由使用者从 Apple 获取；内核同时包含不同许可的代码，合并产物不宜再分发。构建过程本身是自动的，`tools/build` 就是入口。

> 以下「USB 供盘」章节是 11 月 19 日那一代实测，仍然有效但不再是主线。

**USB 供盘版已在 OPD2413 上实测。** iPadOS 17.7.11（21H461）通过 Fastboot 临时启动，电脑持续通过 USB 提供 OS 和 SystemOS。平板能从锁屏上滑进入主屏幕，并响应横滑和点按。

**USB 块设备和自动触控源码已公开。** 内核对象和源码内核链接已在现有构建树通过验证。配套驱动归档、预链接和干净环境的整链实测仍在整理。下文的设备进展对应维护者原来的实测版。

## 实测进展

2026 年 11 月 19 日，在 OPD2413 上完成以下验证。

| 功能 | 结果 |
| --- | --- |
| Fastboot 临时启动 | 成功进入 iPadOS 锁屏和主屏幕 |
| 内屏显示 | 能显示启动图、锁屏及主屏幕 |
| 全程 USB 供盘 | OS、SystemOS 和两份校验清单均由电脑提供，进入主屏幕后仍持续读盘 |
| 自动触控 | 启动后自动加载 NT36536 固件到易失 SRAM，并在后台采集触控 |
| 锁屏上滑 | 能进入主屏幕 |
| 主屏幕交互 | 横滑或点击有效 |

全程 USB 版测试中，电脑累计传输了约 4,828 MiB，设备端未记录到块读取错误。后台记录到 243 次 HID 触控事件分发，报告错误为 0。这是一次实机测试的结果，长时间使用和更多设备上的稳定性仍需验证。

## A830 GPU 实测进展

一加平板 2 Pro（OPD2413）的本地 UFS 实验镜像已实现 A830 GPU 参与桌面合成和画面输出。实际操作中，桌面滑动流畅。使用 SYSMEM 渲染和 BGRX 扫描输出后，主屏幕、App 资源库和 Dock 的蓝色图标均显示正常。

上面的 GPU 结果来自本地 UFS 实测镜像。USB 供盘版已验证的功能见上表，USB 环境中的桌面 GPU 加速仍待验证。已有配套 USB 镜像的同型号设备可以按下方步骤临时启动，测试内屏显示和触控。

## USB 启动方式

[USB 供盘版快速开始](docs/usb-quickstart.md)汇总了已验证的设备范围、文件要求、临时启动和验收步骤。

电脑保存 OS、SystemOS 及对应的校验清单，供盘程序通过 USB 响应平板的读取请求。平板通过 `fastboot boot` 临时加载启动镜像，运行期间保持电脑供盘。

这一方式让同型号设备可以使用各自电脑上的文件目录。已实测的供盘脚本接受 `--images-dir`，目录中使用以下文件名。

```text
images/
  OS.raw
  SystemOS.dmg
  OS.manifest.bin
  SystemOS.manifest.bin
```

这些文件必须与 USB 启动镜像的系统版本和校验清单匹配。材料准备和打包要求见[从零开始的执行顺序](docs/usb-source-build.md#从零开始的执行顺序)。

已有配套 USB 启动镜像和供盘文件时，在 Windows PowerShell 中操作。

1. 连接 OPD2413 并进入 Fastboot。运行 `fastboot devices` 确认目标设备，再运行 `fastboot boot <USB 启动镜像路径>` 临时启动。此命令不刷写分区。
2. 等 Windows 的 Apple USBMux 服务识别来宾后，在仓库根目录运行 `python scripts/serve-usb-blocks.py --images-dir "<供盘目录>"`。将占位路径换成 Windows 可以访问的实际目录。
3. 保持 USB 数据线和供盘程序运行。看到锁屏后，用内屏从底部上滑进入主屏幕，检查横滑和点按。

完整命令和主机要求见[临时启动并运行 USB 供盘](docs/usb-source-build.md#临时启动并运行-usb-供盘)。

## 触控实现

触控控制器为 Novatek NT36536，使用匹配的 XN242 固件。当前实现通过 QUP SPI 与 GPI DMA 读取芯片报告，再转换为 iPadOS 原生 HID 事件。

实测中，直接轮询 GPIO 电平只能捕获少量报告。启用 GPIO162 下降沿锁存后，成功采集到底边触点、连续移动及抬手，并完成锁屏解锁。自动触控版沿用这条路径，在显示和 HID 服务就绪后启动后台采集。

## 后续工作

- 补齐配套驱动归档与最终预链接的公开构建入口，在干净环境完成 USB 版整链复现。
- 验证持续触控、更多手指操作，以及休眠和唤醒后的恢复。
- 完善电源键、音量键等按键映射。短按电源键锁屏尚未实现。
- 分析启动阶段的大量小读，缩短等待时间。
- 逐项验证 CPU 多核心、音频、网络、充电和电量显示，并验证 USB 供盘下的桌面 GPU 加速。

功能状态以实测记录为准。其他机型或其他固件版本的结果，需要单独复现。

## 从源码构建

第一次操作请从[从零开始的执行顺序](docs/usb-source-build.md#从零开始的执行顺序)读起。清单逐步列出需要的输入、生成的文件和首次构建的停点。

[生成 boot.img 并临时启动](docs/usb-source-build.md#生成-bootimg)列出了打包输入、完整命令和 USB 供盘顺序。

把本页发给 AI 时，请让它先读 [AGENTS.md](AGENTS.md)，并以「内屏从锁屏上滑进入主屏幕，横滑和点按有效」作为实机验收。

[USB 构建准备说明](docs/usb-source-build.md)包含 iPadOS 供盘材料和信任缓存的生成、启动镜像打包、Windows USB 服务以及触控固件校验。板级 UEFI、USB／触控对象和源码内核链接已在主机端验证。

## 一起参与

修复请以 `main` 为目标提交 Pull Request。为方便其他人复现，建议每个 PR 聚焦一个问题，并写明测试机型、系统版本、修改效果和未验证部分。

提交 Issue 时，请包含以下信息。

- 平板型号、实验镜像名称或源码提交。
- 电脑操作系统、USB 连接方式、所用 iPadOS 版本。
- 复现步骤及最后正常的阶段，例如启动图、锁屏或主屏幕。
- 相关日志片段，以及问题是否每次出现。

分享日志前请移除设备序列号、个人目录和其他个人信息。对启动和输入问题，带时间顺序的日志有助于把供盘、驱动和界面行为对应起来。

[反馈问题](https://github.com/linux0922/UniXNU-erhai/issues) · [提交修复](https://github.com/linux0922/UniXNU-erhai/pulls)

## 项目来源

本项目基于 OPD2413 设备仓库继续开发，实验版使用的设备基线为 `c18858bb442308cd6ed5dcf8539fb82e8ecb8fb1`。感谢 UniXNU 及各设备移植项目提供的代码、工具和调试经验。各组件沿用其原有许可，具体以对应文件和上游仓库为准。

- [UniXNU 核心项目](https://github.com/UniXNU/UniXNU)
- [OPD2413 设备适配上游](https://github.com/xuqian-git/UniXNU-erhai)
- [设备仓库源项目](https://github.com/wally001012-cyber/UniXNU-erhai)
- [SM8750 / 一加 13T 适配参考](https://github.com/IssacL04/UniXNU-Sun_SM8750)
- [同型号 Linux 与触控驱动参考](https://github.com/yzddmr6/linux-sm8750-erhai)
