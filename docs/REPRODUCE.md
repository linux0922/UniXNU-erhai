# 一键组装本地 UFS 镜像

适用设备为 OnePlus Pad 2 Pro（OPD2413），系统为 iPadOS 17.7.11（21H461）。目标平板需要解锁引导加载器，并且已经准备与本机输入对应的 UFS 系统卷。组装命令在电脑上生成镜像，临时启动使用 [INSTALL.md](INSTALL.md) 的 Fastboot 步骤。

## 新用户准备自己的桌面镜像

使用 Windows、Linux 或 WSL 和 Python 3.11 或更新版本。克隆仓库后，把下列五个输入放进 `local-parts/`：

| 文件 | 来源 |
| --- | --- |
| `kernel.macho` | 已实测桌面配置的内核载荷，SHA-256 以 [配置清单](../baseline/reproduction.json) 为准 |
| `uefi-prefix.bin` | 对应桌面配置的完整引导前缀，含 boot shim |
| `kernel.macho.gpuaddon` | 与该内核匹配的已锁定 GPU addon |
| `kernel.macho.trustcache` | 与本机系统和上述 addon 匹配的信任数据 |
| `data.dbrdisk` | 为本机系统准备的 Data seed |

用目标平板的 chip ID、本机 UFS 系统卷的 APFS UUID 和 Linux setup 镜像执行。以下为 PowerShell 示例，尖括号中的内容换成你自己的值。chip ID 可在已授权的 Android ADB 中用 `adb shell getprop ro.boot.chipecid` 读取。

```powershell
$env:UNIXNU_UNIQUE_CHIP_ID = '<目标平板的 chip ID>'
python tools/build reproduce --profile desktop --parts ./local-parts --root-uuid "<本机 APFS UUID>" --setup-boot ./ubuntu-pad2pro-v0.6.0-setup-boot.img --out ./out/erhai-desktop.img
```

这条命令生成目标设备的 ADT、从 setup 镜像提取带 splash 保留区的 DTB、使用仓库锁定的桌面启动配置并校验成品。若 `local-parts/` 已有匹配的 `erhai-splash.dtb`，可以省去 `--setup-boot`。setup 镜像要求的 SHA-256 为 `78bd6c5596e8d2a6740d6593830457233c35355ffc14965760ffea5dc6056a45`。

想编译新内核而非复用锁定的内核时，可用下一节的源码构建入口。第三方目标设备仍需单独实测。

## 从源码生成桌面候选

在 Linux 或 WSL 中使用已经完成引导编译和 ABI 审查的 XNU 树，备齐 [本机 USB 输入](BUILD.md#assemble-the-desktop-usb-and-touch-companion) 和桌面所需的固件、addon、信任数据及 Data seed。下面的一条命令会拉取依赖、生成 USB 配套归档和内核、生成 ADT 与 DTB，并组装成品：

```bash
tools/build all --skip tree --tree "$XNU_TREE" --unixnu "$UNIXNU_CHECKOUT" \
  --darwinboot "$DARWINBOOT_DRIVER_DIR" --usb-source-inputs "$USB_INPUTS" \
  --prelink-kernelcache "$KERNELCACHE_21H461" --setup-boot "$SETUP_BOOT" \
  --prefix "$UEFI_PREFIX" --addon "$GPU_ADDON" --trust "$TRUST_CACHE" --data "$DATA_SEED" \
  --root-uuid "$ROOT_UUID" --toml baseline/desktop/unixnu.toml --out out/erhai-desktop-source.img
```

先在当前终端设置目标设备的 `UNIXNU_UNIQUE_CHIP_ID`。也可以用 `--adt` 指向已为本机生成的 ADT。脚本会从本地 21H461 kernelcache 核对 USB ABI，生成全部 15 个归档成员所需的产物。已跑通的构建使用了准备好的 XNU 树和本机已有的引导前缀、GPU addon 及系统相关输入。构建成功后按 [Fastboot 步骤](INSTALL.md) 临时启动。桌面和 GPU 验收以 [实测记录](STATUS.md) 为准。

## 从本机已有参考镜像组装

| 配置 | 原始参考镜像 | 实机记录 |
| --- | --- | --- |
| `desktop` | `erhai-repro-gpu.img` | 12 月 5 日进入桌面，颜色、亮度和滑动正常 |
| `wifi-uiwait` | `Mu-erhai-local-ufs-smp8-a830-ngp-wifi-mhiframe-uiwait.img` | 12 月 3 日进入设置，背光可见，WCN7860 已枚举，MHI READY 未置位 |
| `wifi-bhi` | `Mu-erhai-local-ufs-smp8-a830-ngp-wifi-mhiframe-bhi.img` | 离线通过，原始镜像待上机，增加 BHI、BHIE 和执行环境读回 |

原始镜像及其通用组件的完整 SHA-256 见 [配置清单](../baseline/reproduction.json)。

如果已有本机原始参考镜像，可以直接校验整图、解包并重新组装。

```bash
python tools/build reproduce --profile desktop --base ./erhai-repro-gpu.img --out ./out/erhai-desktop.img
```

如需逐项准备输入，可以先将本机镜像的八个部件导出到新目录，再用 `--parts` 组装。此时可传 `--against` 指定同一设备的参考图，用于核对拆包结果。

```bash
python tools/inspect-image ./my-reference.img --extract ./local-parts
```

| 文件 | 来源 |
| --- | --- |
| `kernel.macho` | 对应配置的本地内核载荷，保留 ERHLZMA1 封装 |
| `uefi-prefix.bin`、`erhai-splash.dtb`、`unixnu.toml` | 对应配置的完整引导前缀、含 splash 保留区的板级 DTB 和启动配置 |
| `kernel.macho.gpuaddon` | 与对应内核搭配的 S9 GPU addon |
| `kernel.macho.adt` | 根据本机 chip ID 和 UFS 系统卷 UUID 生成，见 [BUILD.md](BUILD.md) |
| `kernel.macho.trustcache`、`data.dbrdisk` | 与本机系统和 GPU addon 匹配的信任数据和 Data seed |

组装前检查通用部件的 SHA-256，组装后回读校验，再写入目标路径。组装会生成新的容器，整镜像哈希可能随 FAT 布局、压缩器和本机输入变化。

`desktop` 已用 Windows 一键重组后在 OPD2413 上临时启动。维护者实测可进入桌面、滑动和调节亮度。对应重组镜像 SHA-256 为 `90789c3bb8e5934a1708a45e76af983b3499113c0b6ff7ef9673743094a80f67`。本轮未记录 GPU 交帧计数。

仓库提供组装工具、驱动源码和哈希清单。从全新克隆开始的源码编译使用 [BUILD.md](BUILD.md) 中的 `tools/build all`，仍需本机系统输入及配套构建对象。已有源码构建镜像在 PID 1 启动后停在首帧之前，见 [实测状态](STATUS.md)。
