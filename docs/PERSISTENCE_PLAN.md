# UEFI 启动项维护与签名构建说明 (`PERSISTENCE_PLAN.md`)

本仓库在 UEFI 侧严格保持**零特权逻辑、零证书/底层写入代码**：所有运行期行为均仅调用标准 UEFI Boot Manager 变量（`Boot####` / `BootOrder` / `BootNext`），产物统一经本机 Authenticode 双签以配合标准 UEFI Secure Boot 验签流程。

---

## 1. 标准 UEFI `BootOrder` + `BootNext` 双保险维护

当 `ENABLE_NVRAM_PERSIST=1`（按 target 独立配置：`vivo-pd2606` 默认 `1`，`redmagic-sm8975` 默认 `0`）时，`PmicWdog.c` 中的 `SfbPersistEnsureBootEntry(ImageHandle)` 在每次启动时执行纯标准 UEFI 维护：

1. **复用已有 `Boot####`**：遍历当前 `BootOrder` 与 `Boot7777`，匹配 `FilePathList` 指向 `\EFI\Boot\BootMenu.efi` 的启动项（若被固件/OTA 清除则按短路径重建 `Boot7777`）。
2. **仅在顺序偏移时修复 `BootOrder[0]`**：若 `BootOrder[0]` 已经指向自己且无重复项，则**跳过写入**（减少 NVRAM 写放大）；仅当固件把原生 `OS Loader App` 顶回首位时重新置顶。
3. **同步写入 `BootNext`**：同时将 `BootNext` 指向该 `Boot####`。即使 OEM 的 `PlatformBootManager` 在下次开机时强行重排 `BootOrder`，UEFI 规范保证 `BootNext` 始终先于 `BootOrder` 执行；而若 `BootNext` 因异常断电丢失，`BootOrder[0]` 仍可兜底。
4. **易失 RAM 防重入保护**：`LinuxLoader.c` 入口通过无数据指针的私有 DXE Protocol GUID 做单次启动防重入。即使同一次启动中 BDS 先跑完 `BootNext` 又顺延到 `BootOrder[0]`，第二次进入会立即返回 `EFI_WARN_STALE_DATA`，保证 `BootMenu.efi` 与 `MemPatchDrv.efi` **单次开机只执行一次**，随后平稳进入原生 `OS Loader App`。

---

## 2. UEFI Secure Boot Authenticode 双签规范

- **双文件必须同证书签名**：在标准 `SecureBoot=1` 环境下，BDS 会验签 `\EFI\Boot\BootMenu.efi`，而 `BootMenu.efi` 调用 `gBS->LoadImage(\efisp\MemPatchDrv.efi)` 时 DXE Core 同样会验签驱动。因此构建脚本会对两份 `.efi` 自动执行 SHA-256 PE/COFF Authenticode 双签（不附加 `/tr` 时间戳和 `/ph` 页哈希）。
- **密钥隔离**：私钥与证书（`keys/`、`*.key`、`*.pem`、`*.pfx`、`*.der` 等）严格列入 `.gitignore`，绝不入库，也绝不将任何签名或底层部署逻辑编入 `.efi` 产物。
- **备份护栏**：任何涉及 NVRAM 的实机变更前，务必备份原始 `uefivarstore` 至 `dumps/`，可用 `reference/vivopd2606/src/varstore_fs.py` 校验结构完整。

---

## 3. 红魔 SM8975 平台 NVRAM / `BootOrder` 实测结论

通过对实机 `uefi_dtb_a`、`uefi_a`（`VariableDxe` / `BdsDxe`）、`uefivarstore`、`logfs` 与运行时变量枚举的交叉核验，红魔 SM8975（UEFI 7.0 / OSSUEFI 3.2）行为如下：

1. **配置来源**：SM8975 将 UEFI 平台配置编译在 `uefi_dtb_a` 的 `/sw/uefi/` 与 `/sw/secparti/` 节点中（非文本 `uefiplat.cfg`），其中 `/sw/uefi/int_param/AllowNonPersistentVarsInRetail = 1`，且未显式配置 `VarStoreQseeStorId`。
2. **默认存储路由**：`VariableDxe` 按 `LA + UFS` 默认策略将 `VarStoreQseeStorId` 设为 `4`（指向 UFS LUN4 的 GPT 分区 `uefivarstore`，而非 RPMB），软分区表 `PTBL`（`LBA 0`）划分 `id = 2, 3, 4, 6` 四张表。
3. **当前退化为 `VOLATILE` 的原因**：
   - `uefivarstore` 在 `DStr` v`0x0105` 头部的 `+0x2c..+0x4c` 含 32 字节硬件密钥 HMAC；熔丝生效后，原分区残留的产线未熔断期全零 HMAC 表触发校验失败（`0x107`）。
   - 固件策略对校验失败拒绝自动覆写重建，而是静默降级为纯内存表（置位 `VolatileTables`）；配合 `AllowNonPersistentVarsInRetail = 1`，`BdsDxe` 仅记录 `INFO: UEFI NV tables are enabled as VOLATILE!` 后继续开机。
   - 整分区擦空（抹掉 `LBA 0` 的 `PTBL`）后完整开机回读亦保持全零，不自动写盘。
4. **对 `BootOrder` 的实际影响**：在 `VOLATILE` 模式下，`SetVariable` 仅驻留本次启动内存、`SyncTable` 为空操作，`BdsDxe` 每次冷启动都会在内存中重新生成 `Boot0000..Boot0007`（`Boot0007 = OS Loader App`）。因此 `targets/redmagic-sm8975/target.json` 默认关闭 `enable_nvram_persist`（`false`），避免无意义的易失写操作。
