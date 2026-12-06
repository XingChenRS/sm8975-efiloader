# SM8975 (`NX819J`) 无损多系统存储规划方案 (`MULTIBOOT_STORAGE_PLAN.md`)

> **核心原则**：**零侵入原厂 Android 分区体系**（不修改 `userdata`、`super`、`boot`、`vendor_boot`、`persist`、`qmcs` 及全部 125 个已有 LUN4 分区的起止 LBA 与 GUID），优先利用 UFS 磁盘中**原厂未分配的保留尾区**构建独立的多系统引导与实验空间，且随时可 100% 字节级回滚至 `images/gpt_main4.bin` + `images/gpt_backup4.bin`。

---

## 1. 全盘 UFS 6-LUN 保留空间核查结果

基于本地 `images/gpt_main0..5.bin` 的实测解析（4 KiB 物理扇区，UFS 4.10 总容量 256 GB）：

| UFS LUN | 总容量 | 已用 GPT 槽位 / 上限 | 尾部未分配保留区 | 适用性评估 |
| :---: | :---: | :---: | :---: | :--- |
| **LUN0** | 232.79 GiB | 12 / 32（余 20 槽） | 0 MiB（`userdata` 占满 212 GiB，已用 6.6 GiB / 空余 205 GiB；另含 `rawdump` 768 MiB） | **二期大容量扩容候选**（不碰 `userdata` 方案暂不动它） |
| LUN1 | 20.00 MiB | 10 / 32 | 12.40 MiB | XBL A 引导 LUN，严禁改动 |
| LUN2 | 20.00 MiB | 10 / 32 | 12.40 MiB | XBL B 引导 LUN，严禁改动 |
| LUN3 | 32.00 MiB | 3 / 32 | 30.72 MiB | CDT/DDR 校准 LUN，严禁改动 |
| **LUN4** | **6.00 GiB** | **125 / 128（余 3 槽）** | **`LBA 934297..1572857` = `2494.38 MiB`（约 2.44 GiB）** | **★ 一期首选黄金试验区**：纯未分配空间，零 Android 依赖，已有 3 个空闲 GPT 槽位 |
| LUN5 | 32.00 MiB | 7 / 32 | 5.22 MiB | Modem EFS/校准 LUN，严禁改动 |

> **为什么 `qmcs` 不够用？**
> `qmcs`（LUN4 Slot 34）容量仅 `30 MiB` 且为 4K 扇区 FAT12，仅适合存放 `BootMenu.efi`、`MemPatchDrv.efi` 及少量诊断/崩溃日志转储；无法容纳 Linux 内核 + initramfs + DTB + GRUB/systemd-boot，更放不下 UniXNU 的 `kernel.macho` + ramdisk/root 或 WinPE `boot.wim`。

---

## 2. 一期方案（推荐立即落地）：LUN4 保留尾区零侵入划区

经实机只读全扇区扫描验证（`dd if=/dev/block/sde` 覆盖全部 `2494.38 MiB` 尾区）：
- **`LBA 934297 .. 1572854`（`2494.37 MiB`）实测 100% 全零（`0` 个非零字节）**，且 Linux 内核仅枚举到 `/dev/block/sde125`（`qwesliccache`），不存在 `/dev/block/sde126` (`last_parti`)；所有固件（`xbl_a`/`uefi_a`/`uefi_dtb_a`/`vendor_boot_a`）与 Android `fstab`/`rc` 均**零引用** `last_parti`。
- **实测安全隔离带**：在紧邻 Backup GPT 前的最后 3 个扇区（`LBA 1572855..1572857`）发现 115 字节的高通/Android A/B 槽位属性镜像残余。为确保绝对安全，`tools/plan_multiboot_gpt.py` **强制留出尾部 1 MiB 安全隔离带（`LBA 1572608..1572857` 完全不分配）**，新分区严格锁死在全零实锤且首尾 1 MiB 对齐的 **`LBA 934400 .. 1572607`（精确 `2493.00 MiB`）**内：

### 布局 A：`dual`（默认，留 1 槽备用）

| GPT 槽位 | 分区名 | 类型 GUID | LBA 范围 (4K) | 容量 | 建议文件系统 | 用途 |
| :---: | :--- | :--- | :---: | :---: | :---: | :--- |
| 0..124 | 原厂 125 个分区 | **原样保留** | `7 .. 934296` | 3.56 GiB | 不动 | Android 固件/系统分区，**100% 字节级一致** |
| *(隔离)* | *头部对齐缓冲* | — | `934297 .. 934399` | 412 KiB | 不动 | 1 MiB 对齐隔离带（实测全零） |
| **125** | **`efi_esp`** | Basic Data (`EBD0A0A2-...`) | `934400 .. 1065471` | **512.00 MiB** | **FAT32 (4K)** | 统一多系统引导区（**严禁使用 `C12A7328-...` ESP GUID**，因原厂 `android_esp_a` 用该 GUID 作为 `OSLoaderApp -> ProcessPil(ABL_IMAGE)` 唯一索引；Basic Data GUID 下 UEFI `FatDxe` / Linux / UniXNU / Windows 均可无缝挂载） |
| **126** | **`alt_os`** | Linux FS (`0FC63DAF-...`) | `1065472 .. 1572607` | **1981.00 MiB** | **EXT4**（或 APFS/HFSX） | 主线 Linux（Arch Linux ARM / postmarketOS）最小根文件系统，或 UniXNU 根镜像区 |
| 127 | *(空闲预留)* | — | — | — | — | 保留 1 个 GPT 槽位备用 |
| *(隔离)* | *尾部安全隔离带* | — | `1572608 .. 1572857` | ~1.0 MiB | **不动** | 完整避开 `LBA 1572855..1572857` 属性残余与 Backup GPT |

### 布局 B：`split`（同时并存 Linux + UniXNU 双实验根）

| GPT 槽位 | 分区名 | LBA 范围 (4K) | 容量 | 用途 |
| :---: | :--- | :---: | :---: | :--- |
| **125** | **`efi_esp`** | `934400 .. 1065471` | **512.00 MiB** | FAT32 多系统引导区 |
| **126** | **`linux_root`** | `1065472 .. 1327615` | **1024.00 MiB** | 主线 Arch Linux ARM / Alpine 根分区 |
| **127** | **`unixnu_os`** | `1327616 .. 1572607` | **957.00 MiB** | UniXNU RAMRoot / APFS / HFSX 测试区 |

---

## 3. 安全操作警示与标准落地流程

> [!CAUTION]
> **严禁使用 `fastboot flash partition:4` 刷写无损 GPT！**
> 经核查 `PartitionTableUpdate.c` 中的高通原生 `WriteGpt()` 实现，它在写入新 GPT 之前会执行 `ErasePartition(BlockIo)` **清空整块 LUN4**，会连带抹掉 `uefi_a` / `tz_a` / `hyp_a` / `boot_a` / `qmcs` / `modem_a`！

### 安全的两种无损写入方式（均只写头 6 扇区 + 尾 6 扇区，中间数据零触碰）

#### 方式 1：EDL 9008 精确只写头尾 12 扇区（最稳、0.1 秒完成）
1. 离线生成并校验 GPT 二进制与 EDL XML：
   ```powershell
   python tools/plan_multiboot_gpt.py --layout dual --out-dir dist/multiboot-gpt
   ```
   脚本会断言所有 125 个原厂分区字节级完全一致、新分区无重叠、Primary/Backup GPT CRC32 均通过校验（精确覆盖 LUN4 尾部 `LBA 1572858..1572863` 共 6 个扇区 = 4 扇区 Backup Entries + 1 扇区填充 + 1 扇区 Backup Header），并输出：
   - `gpt_main4_multiboot_dual.bin`（24 KiB，LBA `0..5`）
   - `gpt_backup4_multiboot_dual_full6s.bin`（24 KiB，LBA `1572858..1572863`）
   - `rawprogram4_multiboot_dual_gpt_only.xml`（仅写头尾这 12 个扇区）
   - `rawprogram4_restore_stock_gpt_only.xml`（配套 `gpt_main4_stock.bin` + `gpt_backup4_stock_full6s.bin`，一键 100% 字节级还原）
2. 刷完重启进入 `BootMenu.efi` → `USB Mass Storage` → `Export a Partition` → `LUN 4` → 选择 `efi_esp` (`RW`)，在 PC 上格式化为 FAT32（4K 扇区）并拷入引导文件；退出 MSC 后 `BootMenu.efi` 会**自动热刷新存储栈**，进入 `Volumes & EFI Browser` 即可直接看到 `[FAT ] efi_esp` 并启动 `.efi`！

#### 方式 2：纯 UEFI `USB Mass Storage`（免切 EDL）
1. 先在 `Superfastboot` 中备份当前 LUN4 GPT 以留底：
   ```powershell
   python tools/sfb_fetch.py gpt4 -o dumps/gpt_main4_live_backup.bin
   ```
2. 在 `BootMenu.efi` 进入 `USB Mass Storage` → `Export a Whole LUN` → `LUN 4` (`RW`)。
3. 在主机侧（Linux/WSL 或支持 4K 扇区 GPT 的工具）将校验通过的 `gpt_main4_multiboot_dual.bin` 写入 LBA `0..5`、`gpt_backup4_multiboot_dual_full6s.bin` 写入 LBA `1572858..1572863`（或用 `sgdisk` 仅在 LBA `934400..1572857` 新建分区），安全弹出磁盘。
4. 机身退出 MSC 后，`BootMenu.efi` 自动执行 `SfbRefreshAllStorage()` 重新解析 LUN4 GPT 并绑定 FAT/EXT4 驱动，无需重启立即可见新分区。

---

## 4. 二期大容量方案（已实现工具化）：LUN0 切分 64 GiB `ios_userdata`

针对完整 iOS 27 (`iPhone17,2_27.0.1_24A446`, `OS` + `Cryptex1,SystemOS` + 持久 `Data` 需 12–64 GiB 连续空间，采用 UniXNU `SHNGROOT` 单分区窗口布局)，本仓库已提供 `tools/plan_lun0_ios_gpt.py`：

### 4.1 实机 LUN0 (`sda`) 几何与切分方案（4 KiB 物理扇区，CRC32 `0x52081d2f`）

| GPT 槽位 | 分区名 | LBA 范围 (4K) | 容量 | 说明 |
| :---: | :--- | :---: | :---: | :--- |
| `0..10` | `ssd` / `persist` / `frp` / `super` / `vbmeta_system_*` / `metadata` / `rawdump` | `7 .. 5466143` | 20.85 GiB | **100% 字节级原样保留**（零改动） |
| **`11`** | **`userdata`** | `5466144 .. 44247807` | **147.94 GiB** | 保留原厂 `TypeGUID` / `UniqueGUID` / `StartLBA`，仅前移结束扇区供 Android 17 使用 |
| **`12`** | **`ios_userdata`** | `44247808 .. 61025023` | **64.00 GiB** | 精确 `16,777,216` 扇区，首尾严格 1 MiB 对齐，直接对接 UniXNU `[userdata]` |
| `13..31` | *(空闲预留)* | — | — | 仍保留 19 个空闲 GPT 槽位可扩展桌面 Linux 分区 |

### 4.2 实机加密注意事项与标准刷写/还原步骤

> [!IMPORTANT]
> **切勿在不格式化的前提下原地硬缩现存 `userdata`！**
> 经实机 Android 17 日志 (`sm8975_diag/ramoops.txt`) 核实，原厂 `/dev/block/sda12` (`dm-60`) 采用 **`F2FS` + 高通 UFS ICE 硬件内联元数据加密 (`dm-default-key` / `wrapped_keys=1`)**。修改 `userdata` 结束扇区后，必须擦除 `metadata` 并在原厂 Recovery 执行一次 **Format Data**（或 `fastboot -w`），让 Android 17 按 `147.94 GiB` 自动重建全新的 `F2FS + ICE` 加密文件系统（Android 17 的系统功能、TEE、指纹、基带 100% 不受影响）。

1. **生成并校验 LUN0 分区表与 XML**：
   ```powershell
   python tools/plan_lun0_ios_gpt.py
   ```
   产出：
   - `dist/lun0-ios64g/rawprogram0_ios64g_gpt_only.xml`（**推荐**：EDL 仅写头 6 扇区 + 尾 6 扇区 `LBA 61025274..61025279`，0.1 秒完成，不重刷 20GB `super.img`）
   - `dist/lun0-ios64g/rawprogram0_restore_stock_gpt_only.xml`（一键 100% 字节级恢复原厂 `211.94 GiB` 分区表）
   - `images/rawprogram0_ios64g.xml`（完整线刷包对应的修改副本）
2. **初始化新大小的 Android `userdata`**：
   刷入 `rawprogram0_ios64g_gpt_only.xml` 后，在 `Superfastboot` 擦除 `metadata` 并进入原厂 Recovery 执行一次 **Format Data**，即可双系统无损共存。
3. **其余零侵入备选方案**：若暂不想清 Android 数据，也可通过外接 Type-C 高速 USB3 SSD 运行 Linux / UniXNU。
