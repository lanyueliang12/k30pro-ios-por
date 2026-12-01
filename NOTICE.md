# 许可与上游来源声明 (NOTICE)

本仓库包含 Redmi K30 Pro / K30 Pro 变焦版（`lmi` / `lmipro`）移植 HakiOS（XNU + iOS 16.5）过程中的工程记录、源码补丁、分区/引导辅助脚本与 Windows 刷机工具源码。

## 许可证划分

1. **自研工具、文档与加载器/用户态补丁 — MIT License (`LICENSE`)**
   - `flasher/`（Windows 图形化刷机与分区管理工具）
   - `tools/`（`userdata-carve.py`、`android/f2fs-resize.c` 等，沿用上游 HakiOS 工具目录 MIT 许可）
   - `patches/loader/` 与 `patches/userland/`（基于 HakiOS MIT 代码的增量补丁与自研 hook）
   - `docs/` 与 `README.md`

2. **XNU 内核驱动与内核补丁 — Apple Public Source License 2.0 (`LICENSE.APSL`)**
   - `patches/kernel/` 中基于 Apple OSS XNU（`xnu-8796.121.2`）与 HakiOS 内核树的修改/驱动文件沿用 **APSL 2.0** 协议，保留原始 Apple 与上游作者版权声明。
   - 对 `hfs-627.100.6`（`bsd/hakios_hfs/`）的集成兼容代码与 FileProvider 13-ioctl 补丁片段同样适用 **APSL 2.0**。

## 上游项目与社区致谢

本移植成果建立在以下开源项目与社区研究之上（各部分保留其原始版权与许可证）：

- **OOSEXGANG / HakiOS**：<https://github.com/oosexgang/hakios-xnu-kernel> 与 `hackios-xnu-userland`（XNU 移植基础、EFI 加载器、驱动框架、APFS/userland 工具链）
- **JopangJovan**：<https://github.com/JopangJovan/hackios-xnu-kernel-umi>（小米 10 `umi` SM8250 设备层参考）
- **Liquidation0619**：<https://github.com/Liquidation0619/hakios-thyme-mi10s>（小米 10S `thyme` 中文界面本地化与 `PingFang Medium` 字重保留方案参考）
- **Fsasdddd**：<https://github.com/Fsasdddd/lmi-uefi-touch-gpu>（Redmi K30 Pro `lmi` UEFI 移植、FT3518 触控、Adreno 650 GPU、异步显示及按键/电量/Wi-Fi 参考）
- **dekefake / Evsio0n**：<https://github.com/dekefake/hackios-op8pro> 与 <https://github.com/Evsio0n/instantnoodle-xnu>（SM8250 外设适配与合规分发规范参考）
- **Project-Silicium**：<https://github.com/Project-Silicium/Mu-Silicium>（ARM64 Project Mu UEFI 移植，BSD-2-Clause-Patent / MIT）
- **Mesa / Freedreno**（MIT）、**Linux `ath11k`**（BSD-3-Clause-Clear）与 **Apple OSS (`xnu`, `hfs`)**（APSL 2.0）

## 合规边界

本仓库**不包含、不分发**任何 Apple iOS 系统镜像、IPSW 解包文件、`dyld_shared_cache`、高通/小米闭源固件（`fw-gpu`、`fw-wifi`、`fw-bluetooth`、`fw-audio`、`fw-haptic`、`fw-touch`）、从设备 `xbl` 提取的闭源 UEFI DXE 二进制，以及任何个人设备的实机分区备份或序列号信息。
