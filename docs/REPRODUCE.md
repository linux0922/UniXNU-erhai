# 一键组装本地 UFS 镜像

适用设备为 OnePlus Pad 2 Pro（OPD2413），系统为 iPadOS 17.7.11（21H461）。在 Windows、Linux 或 WSL 的仓库根目录，用 Python 3.10 或更新版本执行：

```bash
python tools/build reproduce --profile desktop --parts ./local-parts --out ./out/erhai-desktop.img
```

| 配置 | 原始参考镜像 | 实机记录 |
| --- | --- | --- |
| `desktop` | `erhai-repro-gpu.img` | 12 月 5 日进入桌面，颜色、亮度和滑动正常 |
| `wifi-uiwait` | `Mu-erhai-local-ufs-smp8-a830-ngp-wifi-mhiframe-uiwait.img` | 12 月 3 日进入设置，背光可见，WCN7860 已枚举，MHI READY 未置位 |
| `wifi-bhi` | `Mu-erhai-local-ufs-smp8-a830-ngp-wifi-mhiframe-bhi.img` | 离线通过，原始镜像待上机，增加 BHI、BHIE 和执行环境读回 |

原始镜像及其通用组件的完整 SHA-256 见 [配置清单](../baseline/reproduction.json)。

## 准备本机输入

如果已有本机原始参考镜像，可以直接校验整图、解包并重新组装。

```bash
python tools/build reproduce --profile desktop --base ./erhai-repro-gpu.img --out ./out/erhai-desktop.img
```

如需逐项准备输入，可以先将八个部件导出到新目录，再用 `--parts` 组装。此时可传 `--against` 指定自己的参考图，用于核对拆包结果。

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

仓库提供组装工具、驱动源码和哈希清单。内核载荷、系统卷和本机输入由使用者准备。从全新克隆开始的源码编译使用 [BUILD.md](BUILD.md) 中的 `tools/build all`，目前仍依赖原始链接配方及配套构建对象，已知源码构建镜像曾停在内核展开阶段。
