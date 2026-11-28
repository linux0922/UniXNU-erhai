# OPD2413 桌面 GPU

适用设备为一加平板 2 Pro（OPD2413，erhai），Adreno 830，iPadOS 17.7.11（21H461）。

## 实测结果

| 配置 | 已验收功能 |
| --- | --- |
| 本地系统卷 GPU 版 | A830 桌面合成和 GPU 帧呈现。主屏幕、App 资源库与 Dock 的颜色正常，触控切换流畅。 |
| USB 供盘版 | 电脑通过 USB 提供系统卷，平板能从锁屏进入主屏幕，横滑和点按有效。 |

GPU 版使用 8 位单平面 `&BGA`，Turnip 使用 SYSMEM，显示端采用 BGRX 通道顺序。上面的 GPU 结果来自本地系统卷版，USB 供盘与 GPU 同时运行仍待验证。

## 临时启动 GPU 版

需要已能从本机系统卷启动的 OPD2413 GPU 镜像，以及 Android Platform-Tools。本页提供实测结果和使用方法，GPU 镜像和对应的完整构建入口仍需另行取得。

1. 用 USB 数据线连接平板，进入 Fastboot 模式。
2. 用 `fastboot devices` 确认列表中是目标平板。
3. 用 `fastboot boot <GPU镜像路径>` 临时启动。这个命令不刷写分区。
4. 进入主屏幕后，滑动页面并打开和关闭 App 资源库。主屏幕与 App 资源库里的 App Store 图标应为蓝色，Dock 的 Safari 图标也应为蓝色。

## 临时启动 USB 供盘版

按 [USB 构建指南](usb-source-build.md#从零开始的执行顺序) 准备与启动镜像匹配的 `OS.raw`、`SystemOS.dmg` 和两份校验清单。用 `fastboot boot <USB镜像路径>` 临时启动，再在 Windows 上按[供盘步骤](usb-source-build.md#临时启动并运行-usb-供盘)运行 `python scripts/serve-usb-blocks.py --images-dir <材料目录>`。使用期间保持数据线与供盘程序运行。
