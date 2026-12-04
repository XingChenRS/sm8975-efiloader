# 下一阶段：RPMB / NVRAM 持久化接入规划 (`PERSISTENCE_PLAN.md`)

当前阶段所有目标配置均保持 **`ENABLE_NVRAM_PERSIST=0`**（零 RPMB/NVRAM 写入），待红魔 `full`/`minimal` 与 vivo 实机稳定性验证完毕后，进入持久化阶段。

---

## 1. 现状与目标差异

| 维度 | 当前阶段（临时引导） | 下一阶段（RPMB / NVRAM 持久化） |
| :--- | :--- | :--- |
| RedMagic 入口机制 | 修改 `uefisecapp_a` 内存伪造 `BootNext=0x7777` | 可选维持内存注入，或写入持久 `Boot####` / `BootOrder` / `BootNext` |
| vivo PD2606 入口机制 | 需预先在 `uefivarstore` 注入 `BootNext` | 主引导自维护 `Boot####` 与 `BootNext`（参考 `reference/vivopd2606/src/Preload/Preload.c`） |
| 看门狗处理 | RedMagic 默认关闭 (`0`)，vivo 默认开启 (`1`) | 随 `target.json` 自动配置，必要时可独立覆盖 |
| 回退与退出安全 | 刷回原厂 `qmcs`/`uefisecapp_a` 即可 | **必须内置菜单级“安全恢复原生 BootOrder / 自卸载”选项** |

---

## 2. 持久化模块实现清单（`ENABLE_NVRAM_PERSIST=1` 时启用）

接入点已预留在 `PmicWdog.c` 的 `SfbPersistEnsureBootEntry(ImageHandle)`：
1. **检查并复用现有 `Boot####`**：
   - 枚举 `BootOrder` 及 `Boot0000..BootFFFF`，比对 `FilePathList` 与当前 `LoadedImage->DeviceHandle + FilePath`，避免每次开机重复创建冗余 `Boot####` 耗尽 RPMB/NVRAM 空间。
2. **写入 `BootNext`（优先）或置顶 `BootOrder`**：
   - 优先使用 `BootNext` 递归维持下次启动指向自己（单次变量覆盖，且失败时 BDS 自动回退 `BootOrder[0]` 即原生 `abl`，风险最低）。
   - 仅当固件策略清除/忽略 `BootNext` 时再考虑调整 `BootOrder`。
3. **强制前置护栏（进入 RPMB 前必须实现）**：
   - 在 `full` 菜单新增 **`Uninstall / Restore Stock BootOrder`** 项：删除自定义 `BootNext` 与 `Boot####`、恢复 `BootOrder` 指向原生 `OS Loader App`，无需 EDL 即可干净退出持久化。
   - 首次写入前强制备份原始 `uefivarstore`（存入 `dumps/`），并用 `reference/vivopd2606/src/varstore_fs.py` 验证格式完整。
   - **绝不**在正常启动的静默循环中无条件重复刷写相同值的 NVRAM 变量（写入前先 `GetVariable` 比对，值已一致则跳过 `SetVariable`，保护 RPMB 写寿命）。
4. **PMIC 硬件看门狗核验**：
   - vivo 等机型开启 `ENABLE_PMIC_WDOG_DISABLE=1` 时，`SfbDisablePmicWatchdog()` 已内置对 `PmicDxe` 可执行段的边界检查，若新固件调整了 `QCOM_PMIC_PWRON_RAW` 偏移会自动安全跳过并打印日志，不会触发异常重启。
