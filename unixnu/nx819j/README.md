# UniXNU Format-2 Device Tree & Profile for RedMagic 12 (`NX819J`, SM8975)

本目录为 RedMagic 12 (`NX819J`, Qualcomm SM8975 / Hawi) 的 **UniXNU Format-2** 设备配置，配合根仓库 `BootMenu.efi`（`SfbMemFixupLib` + `ramoops@0xD7D00000`）与 LUN4 独立 `efi_esp` 分区使用，**无需重写 Mu-Silicium UEFI 或修改 Android `boot.img`**。

## 快速云端构建（GitHub Actions）

在 GitHub 仓库的 **Actions** 页面手动触发 **`Build UniXNU (NX819J SM8975)`** Workflow：
1. 选择 `os_profile`：
   - 默认 **`ipados-27.0.1-24A446`**（`arm64e` / XNU `12377.121.6`，与 `ios-27.0.1-24A446` 同源；先用新版 `BootMenu.efi` 跑一次 `fastboot oem hwdiag` 核对 `ID_AA64ISAR2_EL1` QARMA3 PAC 支持）。
   - 兜底 **`ipados-17.7.11-21H461`**（`arm64` 4K / XNU `10063.141.1`，不依赖 PAC 寄存器，最稳破冰基线）。
2. 第一步保持 `build_kernel=false`：云端 `ubuntu-latest` 约 5 分钟产出 **`UniXNU.efi` + `DarwinBoot` + 编译好的 `nx819j.dtb`**，下载解压拷入 `efi_esp:\EFI\UNIXNU\`，在 `BootMenu.efi` → `Volumes & EFI Browser` 直接启动验证 `UniXNU.efi` 菜单正常加载！
3. 第二步勾选 `build_kernel=true`（按需填入 `ipsw_url`）：云端 `macos-15` Runner 使用 Xcode 编译 XNU `kernel.macho`（注意 Apple IPSW 与个人签名资产不在仓库内保存）。

## 真机启动与崩溃排查

1. 将产物放入 `efi_esp:\EFI\UNIXNU\`（通过 `BootMenu.efi` → `USB Mass Storage` → `Quick RW: efi_esp` 在 Windows 直接拖拽即可）。
2. 退出 MSC 后，在 `BootMenu.efi` 进入 `Volumes & EFI Browser` → `[FAT ] efi_esp` → `\EFI\UNIXNU\UniXNU.efi` → `Boot EFI Application`。
3. 如早期 panic/重启，自动回到 `BootMenu.efi` 后进 `[DBG] Hardware & Ramoops Diag` → `Ramoops Crash Log (0xD7D00000)` 或 `fastboot fetch ramoops ramoops.bin` 直接查看日志。
