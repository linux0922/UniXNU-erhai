# Erhai USB 供盘版快速开始

适用于一加平板 2 Pro（OPD2413），iPadOS 17.7.11（21H461）。USB 供盘版已实测临时启动到锁屏，能够上滑进入主屏幕，并支持横滑和点按。

## 准备文件

- Windows 主机、Android Platform-Tools、Python、Apple USBMux 服务及 USB 数据线。
- 与 OPD2413 和本轮供盘材料配套的 USB 启动镜像。
- 同一轮构建生成的 `OS.raw`、`SystemOS.dmg`、`OS.manifest.bin` 和 `SystemOS.manifest.bin`。

从零准备请按 [USB 构建顺序](usb-source-build.md#从零开始的执行顺序)。仓库当前没有提供预构建 USB 镜像。公开源码链接产物为 `source-kernel.macho`，最终打包还需要配套驱动归档和预链接后的 `kernel.compat.macho`。

实测参考镜像为 `Mu-erhai-ram-recovery-usb-touch-nt36536-auto.img`。已有此参考镜像时可用下列 SHA-256 核对。自行构建的镜像应按对应构建记录校验。

```text
5bbaec7131b4b98707a0bf1836e0bf04103fa6b649acebf43de5277afebbb381
```

## 临时启动

在仓库根目录打开 PowerShell，将示例路径替换为自己的文件位置。

```powershell
fastboot devices
fastboot boot "C:/path/to/boot-usb-touch.img"
```

确认目标是 OPD2413 再执行临时启动。待 Windows 的 Apple USBMux 服务识别来宾后，启动供盘程序。

```powershell
python scripts/serve-usb-blocks.py --images-dir "C:/path/to/usb-materials"
```

保持数据线和供盘程序运行。看到锁屏后从内屏底部上滑，进入主屏幕后横滑一页并点开设置。 [完整操作说明](usb-source-build.md#临时启动并运行-usb-供盘)
