# SM8975 / Qcom Unified EFI Loader

> **Author / Signature**: `mistyluna&sd nw group`  
> **Architecture**: Unified single-image EDK2 UEFI Application (`BootMenu.efi`) + Per-target Resident Driver (`MemPatchDrv.efi`)  
> **Storage Policy**: All custom payloads live strictly inside `qmcs` (4K-sector FAT12); `persist` is never modified; RPMB/NVRAM writes are disabled by default until Phase 2.

---

## 文档索引 (Documentation Index)

| 文档 | 内容摘要 |
| :--- | :--- |
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | 总体架构树、运行时状态机、SM8975 (UEFI 7.0 / OSSUEFI 3.2) 兼容适配细节、GOP UI 与生命周期安全设计 |
| [docs/BUILD_OPTIONS.md](docs/BUILD_OPTIONS.md) | `full` vs `minimal` 双配置差异、`ENABLE_PMIC_WDOG_DISABLE` 与 `ENABLE_NVRAM_PERSIST` 编译开关及构建命令 |
| [docs/TARGETS.md](docs/TARGETS.md) | 按 Target 编译规范（`redmagic-sm8975` / `vivo-pd2606`）、`target.json` 协议、驱动子变体扩展规范 |
| [docs/PERSISTENCE_PLAN.md](docs/PERSISTENCE_PLAN.md) | 下一阶段 RPMB / NVRAM 持久化接入规划、PMIC Watchdog 注意事项与防变砖安全护栏 |

---

## 仓库目录结构

```text
efiloader/
├── README.md                          # 本索引文档
├── build.ps1                          # 顶层一键构建与 FAT12 打包入口
├── .gitignore                         # 忽略 dist/、dumps/、driver/target/、vendor/
├── docs/                              # 架构、编译配置、Target 规范与持久化规划文档
├── targets/
│   ├── redmagic-sm8975/target.json    # 红魔 SM8975 目标配置
│   └── vivo-pd2606/target.json        # vivo PD2606 目标配置
├── loader/                            # 轻量化主仓库跟踪的自研主引导源码覆盖与补丁
│   ├── overlay/                       # 自研 C 模块快照（UiGop / PmicWdog / SfbLogFs / 统一 LinuxLoader）
│   └── patches/                       # 相对上游 vendor/gbl_root_canoe 的完整 UTF-8 补丁
├── driver/                            # 按 Target 隔离编译的 Rust 驻留驱动仓库
│   ├── Cargo.toml                     # features: target-redmagic-sm8975, target-vivo-pd2606
│   └── src/targets/
│       ├── redmagic_sm8975.rs         # 红魔 SM8975 驱动（已实证生效，独立维护）
│       └── vivo_pd2606.rs             # vivo PD2606 驱动骨架
├── tools/
│   ├── pack_qmcs.py                   # 30 MiB 4K 扇区 FAT12 打包与回读 SHA-256 校验脚本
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
开机按住**音量下**进入大字体 GOP 菜单，选择 `Superfastboot` 后在 PC 验证：
```powershell
fastboot devices
fastboot getvar product
fastboot getvar all
```
