# 目标机型与驱动按 Target 编译规范 (`TARGETS.md`)

驻留驱动（`driver/`）中的内存补丁与目标机的原厂 `abl` (`LinuxLoader.efi`) 强绑定，因此不同厂商/机型必须按独立 target 隔离编译，互不污染。

---

## 1. 目录与命名规范

### Target 标识符规范
格式：`<vendor>-<soc_or_model>`（全小写、连字符分隔），例如：
- `redmagic-sm8975`
- `vivo-pd2606`
- `xiaomi-madrid`

对应的三处映射必须严格一致：

| 层级 | 路径 / 名称规范 | 示例（红魔） | 示例（vivo） | 示例（小米） |
| :--- | :--- | :--- | :--- | :--- |
| 目标描述文件 | `targets/<target>/target.json` | `targets/redmagic-sm8975/target.json` | `targets/vivo-pd2606/target.json` | `targets/xiaomi-madrid/target.json` |
| Cargo Feature | `target-<target>` | `target-redmagic-sm8975` | `target-vivo-pd2606` | `target-xiaomi-madrid` |
| Cargo `[[bin]]` | `name = "<target>"` | `redmagic-sm8975` | `vivo-pd2606` | `xiaomi-madrid` |
| 驱动源码文件 | `driver/src/targets/<target_snake>.rs` | `driver/src/targets/redmagic_sm8975.rs` | `driver/src/targets/vivo_pd2606.rs` | `driver/src/targets/xiaomi_madrid.rs` |

---

## 2. `target.json` 字段规范

```json
{
  "target": "redmagic-sm8975",
  "display_name": "RedMagic SM8975 (Hawi)",
  "product_name": "sm8975",
  "arch": "AARCH64",
  "qmcs_image_bytes": 31457280,
  "qmcs_bpb_template": "tools/templates/qmcs_bpb_4k.bin",
  "driver": {
    "enabled": true,
    "feature": "target-redmagic-sm8975",
    "bin": "redmagic-sm8975",
    "stage_path": "efisp/MemPatchDrv.efi",
    "patch_variants": ["patch-fake-relock"]
  },
  "loader_options": {
    "enable_pmic_wdog_disable": false,
    "enable_nvram_persist": false
  }
}
```

- `product_name`：透传给 EDK2 `BOARD_BOOTLOADER_PRODUCT_NAME`，决定 `fastboot getvar product` 返回值及菜单副标题。
- `driver.stage_path`：驱动在 `qmcs` 分区中的固定落盘路径（当前统一为 `efisp/MemPatchDrv.efi`，主引导正常开机时自动加载并驻留）。
- `driver.patch_variants`：可选字符串数组，对应 `driver/Cargo.toml` 中的 `patch-<variant>` feature；`build.ps1` 会把它追加到 `cargo --features`。当前实现：`patch-fake-relock`（RPMB 已解锁 + 显示层伪回锁）与 `patch-no-unlock`（RPMB 保持锁定 + AVB 放行），二者互斥。
- `loader_options`：该机型的默认编译开关，可通过 `build.ps1` 命令行参数临时覆盖。

---

## 3. 驱动子变体扩展约定（面向后续细分补丁类型）

后续在单个 target 下细分补丁类型时，保持如下正交命名约定：
1. 在 `driver/Cargo.toml` 中新增可选 feature，命名格式 `patch-<variant>`（例如 `patch-a`、`patch-b`），在对应 `driver/src/targets/<target_snake>.rs` 内用 `#[cfg(feature = "patch-...")]` 控制；
2. 不破坏默认 target 编译（`--features target-<target> --bin <target>` 始终可独立编通）；
3. 严禁跨 target 共享硬编码偏移量或签名特征；公共辅助函数如需复用，应抽入 `driver/src/common/` 模块。

---

## 4. 驱动运行时契约

所有 `driver/src/targets/*.rs` 必须遵守以下契约：
1. 编译目标固定为 `aarch64-unknown-uefi`，入口返回 `Status::SUCCESS` 以保持驻留（主引导加载后**不会**调用 `UnloadImage`）。
2. 若内部初始化失败，必须返回错误 `Status`（主引导会自动卸载该驱动并继续原生启动，确保不会变砖）。
3. **严禁**修改 `persist` 分区，**严禁**写入 RPMB/NVRAM。
4. 独立编译验证命令：
   ```powershell
   Push-Location driver
   cargo build --release --target aarch64-unknown-uefi --offline --features target-redmagic-sm8975 --bin redmagic-sm8975
   cargo build --release --target aarch64-unknown-uefi --offline --features target-vivo-pd2606 --bin vivo-pd2606
   cargo build --release --target aarch64-unknown-uefi --offline --features target-xiaomi-madrid,patch-fake-relock --bin xiaomi-madrid
   Pop-Location
   ```
