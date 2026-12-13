# 编译配置与可选开关说明 (`BUILD_OPTIONS.md`)

本仓库采用**单一统一 UEFI 应用 (`BootMenu.efi`)** 架构，通过编译时配置组合控制功能集与目标机硬件行为。

---

## 1. 两套构建 Profile（`full` vs `minimal`）

| 特性 / 模块 | `full`（默认，开发与救砖推荐） | `minimal`（极简 Release，**开发期不推荐**） |
| :--- | :---: | :---: |
| 编译宏 `SFB_MINIMAL_BUILD` | `0` | `1` |
| EDK2 INF 入口 | `LinuxLoader.inf` | `LinuxLoaderMinimal.inf` |
| 正常开机默认行为 | 直接进入 `BootMenu.efi`（`multiboot-dev`，选 `Patched Boot Continue` 才挂驱动进 Android） | 静默挂驻留驱动 + 回退原生 Android（未按音量下） |
| 大字 GOP 菜单（签名：`mistyluna&sd nw group`） | ✅（8 项，含 `Patched Boot Continue`） | ✅（极简 2 项：仅 `Superfastboot` + `No Patch`） |
| Superfastboot 基础命令（`getvar`/`flash`/`erase`/`fetch`/`boot`/`reboot`/`exit`） | ✅ | ✅ |
| Superfastboot 拓展回读与 OEM 命令（`fetch lunN/gptN/ramoops/hwdiag/readbuf`、`oem help/hwdiag/parts/read/dump/refresh/edl`） | ✅ | ❌ 不编入 |
| No Patch（不挂驱动直进原生 Android） | ✅ | ✅ |
| USB Mass Storage（导出分区 / 导出整 LUN，支持 RO/RW，RW 退出自动热刷新 GPT 与卷） | ✅ | ❌ 不编入 |
| Volumes & EFI Browser（扁平卷列表，`qmcs` 置顶，FAT + 只读 EXT4 浏览、一键重扫与启动 `.efi`） | ✅ | ❌ 不编入 |
| `Ext4DxeLib` + `DiskIoDxeLib` + `UnicodeCollationEngLib` | ✅ | ❌ 不编入 |
| `SfbMemFixupLib`（UEFI 2.10 `MemoryAttribute` + TZ DDR 合并） | ✅ | ❌ 不编入 |
| LogFS 查看与转储（`\UefiLog_last.txt` / `\ULg*.txt` → `\UEFILOG.DUMP`，自动跳过 NUL 填充） | ✅ | ❌ 不编入 |
| Hardware & Ramoops Diag（CPU/EL/16K 页 `TGran16`/GOP/UFS 尾区报告 + `0xD7D00000` 崩溃日志查看与转储） | ✅ | ❌ 不编入 |
| Power & Reboot 子菜单（Normal / Fastboot / Recovery / EDL / Power Off） | ✅ | ❌ 不编入 |

> [!WARNING]
> **`minimal` 配置仅用于功能完全稳定后的极简发布场景，开发与调试期强烈不推荐使用。**
> 原因：`minimal` 剔除了 LogFS 屏显/转储、USB MSC 导出、卷浏览器和 EDL 重启入口，一旦目标机排错需要抓取 UEFI 日志或通过 MSC/EDL 抢救，需先刷回 `full` 镜像。

---

## 2. 硬件与持久化可选编译宏

### `ENABLE_PMIC_WDOG_DISABLE`（`0` / `1`）
- **作用**：在进入菜单或正常引导前，通过高通 `gQcomPmicPwrOnProtocolGuid` (`81d1675c-86f6-48df-bd95-9a6e4f0925c3`) 关闭 PMIC 硬件 PON 看门狗（内置 PmicDxe PE 可执行段地址校验，防止协议表版本不匹配时误跳）。
- **默认值**：
  - `redmagic-sm8975`：`0`（红魔实测未触发 PMIC 硬件看门狗，默认关闭）。
  - `vivo-pd2606`：`1`（参考 `reference/vivopd2606/src/Preload/Preload.c`，vivo 固件在菜单/Fastboot 停留时需关闭硬件看门狗）。
- **覆盖方式**：`.\build.ps1 -Target redmagic-sm8975 -Profile full -PmicWdog 1`

### `ENABLE_NVRAM_PERSIST`（`0` / `1`）
- **作用**：通过标准 UEFI `RuntimeServices` 维护 `Boot####`、`BootOrder[0]` 与 `BootNext`（位于 `PmicWdog.c` 的 `SfbPersistEnsureBootEntry()`，配合 `LinuxLoader.c` 易失 RAM 防重入标记），确保支持持久化 NVRAM 的机型稳定先进入本引导器。
- **默认值**：
  - `redmagic-sm8975`：`0`（实测红魔 SM8975 UEFI NV 表当前运行在 RAM `VOLATILE` 模式，详见 [PERSISTENCE_PLAN.md](PERSISTENCE_PLAN.md)）。
  - `vivo-pd2606`：`1`（vivo 机型启用标准 UEFI `BootOrder`/`BootNext` 维护）。
- **覆盖方式**：`.\build.ps1 -Target redmagic-sm8975 -Profile full -NvramPersist 1`

### Authenticode 自动双签（`build.ps1`）
- 本机存在 PFX 证书（默认 `keys/mistyluna_uefi_db.pfx`，可通过 `-SignPfx <path>` 指定，均已入 `.gitignore`）时，`build.ps1` 自动调用 Windows SDK `signtool.exe`（`/fd SHA256`，无时间戳/无页哈希）同时签名 `BootMenu.efi` 和 `MemPatchDrv.efi` 后再打包进 `qmcs-*.img`；如需临时跳过签名可传 `-SkipSign`。

---

## 3. 常用构建命令

```powershell
# 红魔 SM8975 — 全功能开发/救砖版（推荐）
.\build.ps1 -Target redmagic-sm8975 -Profile full

# 红魔 SM8975 — 极简 Release 版（仅 hook / Superfastboot / No Patch）
.\build.ps1 -Target redmagic-sm8975 -Profile minimal

# vivo PD2606 — 全功能版（自动开启 PMIC Watchdog 关闭）
.\build.ps1 -Target vivo-pd2606 -Profile full

# 小米 18 Pro Max (madrid) — 全功能版（动态特征 fake-relock 驱动）
.\build.ps1 -Target xiaomi-madrid -Profile full

# 仅编译主控 BootMenu.efi（跳过 Rust 驱动与打包）
.\build.ps1 -Target redmagic-sm8975 -Profile full -SkipDriver -SkipPack
```

> 精简跨 OEM Android 修补独立发布版（含荣耀兼容与预编译 `qmcs-release.img` / TA 补丁脚本）另见伴生仓 [XingChenRS/qc-hawi-customloader](https://github.com/XingChenRS/qc-hawi-customloader) 及其 GitHub Releases。

产物统一输出到 `dist/<target>/<profile>/`（已加入 `.gitignore`，不污染源码树）：
- `dist/<target>/<profile>/BootMenu.efi`
- `dist/<target>/<profile>/MemPatchDrv.efi`
- `dist/<target>/<profile>/qmcs-<target>-<profile>.img`（30 MiB 4K 扇区 FAT12，打包脚本自带回读 SHA-256 校验）
