# SM8975 / Qcom Unified EFI Loader

> **Author / Signature**: `mistyluna&sd nw group`  
> **Copyright**: Copyright (C) 2026 [XingChenRS](https://github.com/XingChenRS)  
> **License**: GNU AGPL-3.0-only. See [LICENSE](LICENSE). Third-party files and the XNU patches keep the licenses named there.  
> **Architecture**: Unified single-image EDK2 UEFI Application (`BootMenu.efi`) + Per-target Resident Driver (`MemPatchDrv.efi`)  
> **Storage Policy**: All custom payloads live strictly inside `qmcs` (4K-sector FAT12); `persist` is never modified; standard UEFI `BootOrder`/`BootNext` maintenance is controlled per target via `enable_nvram_persist`, with zero signing/provisioning logic compiled into EFI binaries.  
> **Minimal Release Companion Repo**: 面向普通用户/跨 OEM 的精简 Android 启动修补版（源码 + GitHub Releases 成品镜像与 TA 补丁脚本）维护在 [XingChenRS/qc-hawi-customloader](https://github.com/XingChenRS/qc-hawi-customloader)。

---

## 文档索引 (Documentation Index)

| 文档 | 内容摘要 |
| :--- | :--- |
| **[docs/BRINGUP_STATUS.md](docs/BRINGUP_STATUS.md)** | **Linux 7.4+ 与 UniXNU (iOS 27 `arm64e`) 实时适配进度总账、已修复/未修复故障复盘、根因分析、避坑准则与接力手册** |
| **[docs/UNIXNU_STAGE2_TO_GPU_KB.md](docs/UNIXNU_STAGE2_TO_GPU_KB.md)** | **UniXNU Stage-2 (`launchd`/`SpringBoard`) 故障树、跨代原生 Metal GPU (SM8550→SM8750→SM8850→SM8975 `Adreno 850v2`) 实证知识库** |
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | 总体架构树、运行时状态机、SM8975 (UEFI 7.0 / OSSUEFI 3.2) 兼容适配细节、GOP UI 与生命周期安全设计 |
| [docs/BUILD_OPTIONS.md](docs/BUILD_OPTIONS.md) | `full` vs `minimal` 双配置差异、`ENABLE_PMIC_WDOG_DISABLE` 与 `ENABLE_NVRAM_PERSIST` 编译开关及构建命令 |
| [docs/TARGETS.md](docs/TARGETS.md) | 按 Target 编译规范（`redmagic-sm8975` / `vivo-pd2606` / `xiaomi-madrid`）、`target.json` 协议、驱动子变体扩展规范 |
| [docs/PERSISTENCE_PLAN.md](docs/PERSISTENCE_PLAN.md) | 标准 UEFI `BootOrder`/`BootNext` 维护、Authenticode 双签规范与红魔 SM8975 NVRAM 实测结论 |
| [docs/LINUXLOADER_PATCH_NO_UNLOCK.md](docs/LINUXLOADER_PATCH_NO_UNLOCK.md) | `patch-no-unlock`（绕过解锁警告/状态检查）与 LinuxLoader 内存补丁技术笔记 |
| [docs/SM8975_HARDWARE_BASELINE.md](docs/SM8975_HARDWARE_BASELINE.md) | SM8975 (`Hawi` / `NX819J`) 硬件与固件基线（CPU/GICv3.1 ESPI/内存图/GOP/UFS/USB/触控/Wi-Fi/Ramoops，供主线 Linux 7.4+ 与 UniXNU 共用） |
| [docs/MULTIBOOT_STORAGE_PLAN.md](docs/MULTIBOOT_STORAGE_PLAN.md) | LUN4 保留尾区无损多系统分区方案 + LUN0 缩容 `userdata` 切分 64 GiB 给 iOS 27 (`ios_userdata`) 方案与一键回滚流程 |
| [docs/UNIXNU_PORTING_PREP.md](docs/UNIXNU_PORTING_PREP.md) | UniXNU Format-2 (`nx819j`) 架构对照、同代 SM8850/SM8750 复用蓝图与分阶段演进设计 |
| [unixnu/nx819j/README.md](unixnu/nx819j/README.md) | UniXNU (`ios-27.0.1-24A446` `iPhone17,2`) 云端并行构建、补丁栈说明、IPSW 准备与真机 `ramoops` 排错指南 |
| [linux/README.md](linux/README.md) | 主线 Linux 7.4+ (Arch Linux ARM) 4K ESP 刷写、内核/DTB (`hawi-redmagic-nx819j.dts`) 编译、固件提取与 ramoops 排错指引 |

---

## 仓库目录结构

```text
efiloader/
├── README.md                          # 本索引文档
├── build.ps1                          # 顶层一键构建与 FAT12 打包入口
├── .gitignore                         # 忽略 dist/、dumps/、keys/、release/、driver/target/、vendor/
├── docs/                              # 架构、编译配置、Target 规范与 NVRAM/签名说明
├── targets/
│   ├── redmagic-sm8975/target.json    # 红魔 SM8975 目标配置（patch_variants + loader_options）
│   ├── vivo-pd2606/target.json        # vivo PD2606 目标配置
│   └── xiaomi-madrid/target.json      # 小米 18 Pro Max (madrid) 目标配置
├── loader/                            # 轻量化主仓库跟踪的自研主引导源码覆盖与补丁
│   ├── overlay/                       # 自研 C 模块快照（UiGop / PmicWdog / SfbLogFs / 统一 LinuxLoader）
│   └── patches/                       # 相对上游 vendor/gbl_root_canoe 的完整 UTF-8 补丁
├── driver/                            # 按 Target 隔离编译的 Rust 驻留驱动仓库
│   ├── Cargo.toml                     # features: target-*, patch-fake-relock, patch-no-unlock
│   └── src/
│       ├── fake_relock.rs             # 通用 PE/ARM64 特征定位模块（跨版本/跨 OEM，fail-closed）
│       └── targets/
│           ├── redmagic_sm8975.rs     # 红魔 SM8975 驱动（支持 patch-fake-relock / patch-no-unlock）
│           ├── vivo_pd2606.rs         # vivo PD2606 驱动骨架
│           └── xiaomi_madrid.rs       # 小米 18 Pro Max 驱动（基于特征定位，fail-closed）
├── linux/                             # 主线 Linux 7.4+ 设备树 (hawi-redmagic-nx819j.dts) 与首启指南
├── unixnu/nx819j/                     # UniXNU Format-2 配置、iOS 27 (24A446) 符号锚点、XNU 补丁栈与迁移脚本
├── tools/
│   ├── pack_qmcs.py                   # 30 MiB 4K 扇区 FAT12 打包与回读 SHA-256 校验脚本
│   ├── sfb_fetch.py                   # Superfastboot 全能回读与诊断包抓取脚本（支持自动分片）
│   ├── sfb_autoloop.py                # Plan B 全自动自迭代工具（push-file / push-dir / auto-sfb / boot / wait-ramoops）
│   ├── plan_multiboot_gpt.py          # LUN4 保留尾区无损多系统 GPT 生成与 CRC32 校验脚本
│   ├── plan_lun0_ios_gpt.py           # LUN0 缩容 userdata 切分 64 GiB ios_userdata GPT 与 rawprogram 生成器
│   ├── build_local_ios_userdata.py    # 本地解包 IPSW (.dmg.aea) 并构建 ios_userdata SHNGROOT v2 刷机镜像
│   ├── mk_efi_esp_4k.py               # 4K 扇区 512 MiB FAT32 Android Sparse ESP 镜像生成器
│   ├── extract_qcom_fw.py             # 离线从 images/ 提取合并 Linux remoteproc (.mbn) 与 Wi-Fi Fig 固件
│   ├── templates/qmcs_bpb_4k.bin      # 4 KiB 扇区 0 BPB 模板
│   ├── build_basetools.bat            # Windows 原生编译 EDK2 BaseTools (VS nmake)
│   ├── build_loader.bat               # Windows 原生编译统一 BootMenu.efi (NDK clang/lld)
│   └── pyshim/                        # Python 3.12 distutils 最小兼容层
├── reference/
│   └── vivopd2606/                    # vivo pd2606 参考工程与 varstore_fs.py
├── vendor/                            # [gitignored] 独立上游子仓库 (gbl_root_canoe / EDK2)
├── dumps/                             # [gitignored] 原始分区 dump 与设备参考镜像，不进代码树
└── dist/                              # [gitignored] 按 <target>/<profile> 隔离的构建与打包产物
```

---

## 快速开始 (Quick Start)

### 1. 构建全功能开发/救砖版（推荐）
```powershell
.\build.ps1 -Target redmagic-sm8975 -Profile full
```
产物位于 `dist\redmagic-sm8975\full\qmcs-redmagic-sm8975-full.img`。

### 2. 构建极简 Release 版（仅 hook / Superfastboot / No Patch，**开发期不推荐**）
```powershell
.\build.ps1 -Target redmagic-sm8975 -Profile minimal
```
产物位于 `dist\redmagic-sm8975\minimal\qmcs-redmagic-sm8975-minimal.img`。

### 3. 刷写 `qmcs` 并验证
```powershell
fastboot flash qmcs dist\redmagic-sm8975\full\qmcs-redmagic-sm8975-full.img
```
开机按住**音量下**进入大字体 GOP 菜单，选择 `Superfastboot` 后在 PC 验证（在机身侧按**电源键**默认选中 `Return to Boot Menu` 可直接返回菜单，或执行 `fastboot oem exit`）：
```powershell
fastboot devices
fastboot getvar product
fastboot getvar all
```
