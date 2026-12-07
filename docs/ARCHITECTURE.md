# 系统架构与 SM8975 适配说明 (`ARCHITECTURE.md`)

## 1. 单应用合并架构与启动状态机

旧版存在 `BootMenu.efi (Rust) -> BDS.efi (EDK2)` 两级加载，且 `BDS.efi` 仅输出 8×19 极小 `ConOut` 文本。现已合并为**单一 EDK2 UEFI 应用 (`\EFI\Boot\BootMenu.efi`)**，取消二级链式加载并重写为统一 GOP 大字 UI（底部固定签名 `mistyluna&sd nw group`）。

```text
XBL -> Qualcomm BDS
  │  (当前阶段：RedMagic 由 uefisecapp_a 内存注入 BootNext=0x7777 -> \EFI\Boot\BootMenu.efi，零 RPMB 写)
  ▼
qmcs:\EFI\Boot\BootMenu.efi
  │  1. 易失 RAM 单次启动防重入标记 (mBootMenuSessionGuardGuid)，防 BootNext+BootOrder 双执行
  │  2. 关闭 UEFI 软件看门狗 (SetWatchdogTimer(0))
  │  3. [可选宏 ENABLE_PMIC_WDOG_DISABLE=1] 关闭高通 PMIC 硬件 PON 看门狗
  │  4. [可选宏 ENABLE_NVRAM_PERSIST=1] 维护标准 UEFI Boot#### / BootOrder[0] / BootNext
  │  5. [MINIMAL Profile] 静默轮询音量下 1000 ms（未按自动挂 MemPatchDrv.efi 进 Android；按住音量下进 2 项极简菜单）
  │     [FULL Profile (multiboot-dev)] 正常开机直接进入大字体 GOP 菜单，方便多系统调试；手动选 Patched Boot Continue 才挂驱动进 Android
  │
  ├─ [MINIMAL Profile — 仅 2 项，严格保持纯粹，零拓展代码编入]
  │    • 正常开机：加载驻留 \efisp\MemPatchDrv.efi -> 返回 EFI_WARN_STALE_DATA -> 原生 abl LinuxLoader -> Android
  │    • 音量下菜单：
  │         1. Superfastboot              -> 标准 getvar/flash/erase/fetch/boot/reboot/exit
  │         2. No Patch (Native Android)  -> 排空按键 -> 返回 EFI_WARN_STALE_DATA
  │
  └─ [FULL Profile (multiboot-dev) — 开机直进 8 项大字体 GOP 菜单 (mistyluna&sd nw group)]
       │
       └─ 1. Patched Boot Continue (Android) -> 清理懒加载模块 -> 驻留 \efisp\MemPatchDrv.efi -> 返回 EFI_WARN_STALE_DATA 带 hook 进 Android
          2. Superfastboot                   -> Google 官方 fastboot 直通：fetch <part|lun0..5|gpt0..5|ramoops|hwdiag|readbuf> + oem help/hwdiag/parts/read/dump/refresh/edl/exit
          3. USB Mass Storage                -> 一键 Quick RW 导出 efi_esp/qmcs/alt_os + 任意分区/整 LUN（RO/RW）；FAT/ESP 临时 RAM 伪 GPT 映射 Basic Data GUID 使 Windows 自动弹盘符，退出前强制 FlushBlocks 并自动热刷新 GPT/卷缓存
          4. Volumes & EFI Browser           -> 延迟拉起 DiskIo+Ext4Dxe -> 扁平卷列表（[BOOT] qmcs 置顶 -> [FAT ] -> [EXT4] -> [REF] 一键重扫）
          5. LogFS View & Dump               -> 懒挂载扫描 \UefiLog_last.txt 与 \ULg*.txt，二分跳过末尾 NUL 填充，转储至 qmcs:\UEFILOG.DUMP 并可滚动屏显
          6. Hardware & Ramoops Diag         -> CPU/CurrentEL/ID_AA64MMFR0(16K 页检测)/GOP/ConfigTables/UFS 尾区诊断 + 0xD7D00000 Ramoops 崩溃日志查看/转储 + 存储热刷新
          7. No Patch (Native Android)       -> 干净卸载延迟挂载的 Ext4/MemFixup -> 排空按键 -> 返回 EFI_WARN_STALE_DATA（不挂 hook 驱动）
          8. Power & Reboot                  -> Normal / Fastboot / Recovery / EDL (9008) / Power Off
```

---

## 2. 生命周期安全设计（防悬空指针）

由于本主引导在正常启动和 `No Patch` 分支会**主动返回 `EFI_WARN_STALE_DATA`**，高通 BDS 随后会卸载 `BootMenu.efi` 的代码页。因此所有可能向全局表注册回调的模块均严格遵守“**延迟挂载 + 退出还原**”原则：
1. **正常开机路径**：不枚举分区、不启动 `Ext4Dxe`/`DiskIo`、不安装 `SfbMemFixup`，将驻留驱动交给固件后立即返回。
2. **`SfbMemFixupLib`**：仅在用户通过浏览器启动外部 `.efi` 应用时调用 `SfbMemFixupInstall()`；若用户返回主菜单选择 `No Patch`，退出前调用 `SfbMemFixupUninstall()` 恢复原始 `gBS->GetMemoryMap`（并重算 `gBS->Hdr.CRC32`）及卸载 `EFI_MEMORY_ATTRIBUTE_PROTOCOL`。
3. **`Ext4Dxe` / `DiskIo` 驱动栈**：仅在进入 `Volumes & EFI Browser` 时延迟启动；选择 `No Patch` 退出前调用 `SfbStopFatStack()` 断开并卸载私有驱动句柄，避免指向已卸载 `.text` 的 `EFI_DRIVER_BINDING_PROTOCOL` 残留。
4. **`SecurityArch` / `Security2Arch` 临时放行**：在 `SuperFbBrowser.c` 仅围绕单次 `gBS->LoadImage` 保存并立即恢复原函数指针，绝不永久覆盖。

---

## 3. SM8975 (UEFI 7.0 / OSSUEFI 3.2) 核心适配清单

1. **双协议分区读取 (`GetHandlePartitionEntry`)**：
   - SM8975 切换为标准 EDK2 `PartitionDxe`，不再安装高通私有 `gEfiPartitionRecordGuid`，而是安装 UEFI 2.7 `gEfiPartitionInfoProtocolGuid`（`Type == 0x02` 时 `&PartInfo->Info.Gpt` 为 `EFI_PARTITION_ENTRY`）。
   - 注意防宏冲突：`PartitionTableUpdate.h` 将 `PARTITION_TYPE_GPT` 重定义为 `1`，因此在 `LinuxLoaderLib.c` 中用字面量 `0x02U` 显式比较并 `#undef` 冲突宏（已反汇编复核 `cmp w9, #0x2`、`add x8, x8, #0x10`）。
   - 已覆盖全仓全部 5 处分区表读取点（`UpdatePartitionEntries`、`PartitionDump`、`PartitionGetInfo`、`GetBlkIOHandles`、`SfbAdvCollectPartitions`）。
2. **UFS 6-LUN 枚举与 4K 扇区**：
   - `EnumeratePartitions()` 对未启用 LUN（LUN6/LUN7）清零 `MaxHandles`，任一 LUN 枚举成功即返回 `EFI_SUCCESS`；LUN3 同时兼容 `4df8`（红魔 SM8975 原生）与 `4f4d`。
   - 修复 `SuperFbAdvanced.c` 中分区字节数硬编码 `* 512ULL` 为 `* BlkIo->Media->BlockSize`（UFS 为 4096B）。
3. **`ErasePartition()` ABI 兼容与写零回退**：
   - 依句柄是否存在 `gEfiPartitionRecordGuid` 自动区分高通旧版 `BlockIo` 与 UEFI 2.7+ 标准 `EraseProt` 作为 `EraseBlocks` 的 `This` 指针；协议缺失或擦除失败时自动回退 1 MiB 分块 `WriteBlocks` 写零 + `FlushBlocks`。
   - `CmdErase` 失败时直接回传真实 `EFI_STATUS`（`Erase failed: %r`）。
4. **`LoadImage` 非空 `DevicePath` 约束**：
   - 高通 SM8975 `CoreLoadImage` 拒绝 `FilePath == NULL`。驻留驱动加载与文件浏览器统一构造 `FileDevicePath(DeviceHandle, RelPath)`，并在需要缓冲读取兜底时同样携带非空 `DevicePath`。
5. **高通 EDK2 GOP UI 与按键消抖规范 (`UiGop.c` / `FastbootMain.c`)**：
   - 渲染完全基于 `EFI_GRAPHICS_OUTPUT_PROTOCOL::Blt`，8×8 点阵字库按屏幕分辨率自适应缩放，支持长列表滚动窗口与 `ConOut` 自动回退。
   - 输入同时支持 `EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL` 与 `ConIn`，以周期 Timer 轮询驱动（规避红魔固件 `WaitForKey` 不触发问题），识别 `SCAN_UP`/`0x09`/`0x104`（音量上）、`SCAN_DOWN`/`0x0A`/`0x105`（音量下）与 `0x102`/`\r`（电源/确认）。
   - 提供静默窗口消抖 `UiSettleAndDrainKeys()`（吸收高通 `ButtonsDxe` 单次按键附带的 30–150 ms 尾随事件），彻底消除菜单穿透与退出回弹；返回 `NATIVE_FALLBACK_STATUS` 前排空按键，防止残留音量下误触原厂 Fastboot。
