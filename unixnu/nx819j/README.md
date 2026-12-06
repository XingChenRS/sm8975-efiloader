# UniXNU Format-2 Device Tree & Profile for RedMagic 12 (`NX819J`, SM8975)

> **实时适配进度、故障复盘与接力路线图**：请优先阅读 [../../docs/BRINGUP_STATUS.md](../../docs/BRINGUP_STATUS.md)。  
> **Stage-2 (`launchd`/`SpringBoard`) 故障树与 SM8975 GPU 跨代实证知识库**：见 [../../docs/UNIXNU_STAGE2_TO_GPU_KB.md](../../docs/UNIXNU_STAGE2_TO_GPU_KB.md)。

本目录为 RedMagic 12 (`NX819J`, Qualcomm SM8975 / Hawi) 的 **UniXNU Format-2** 设备配置，配合根仓库 `BootMenu.efi`（`SfbMemFixupLib` + `ramoops@0xD7D00000`）与 LUN4 `efi_esp` / LUN0 `ios_userdata` (64 GiB) 使用，**无需重写 Mu-Silicium UEFI 或修改 Android `boot.img`**。

---

## 1. 目录结构与补丁说明

```text
unixnu/nx819j/
├── board.toml                                      # Format-2 板级配置 (iOS 27 iPhone17,2, Gunyah SPI-IPI, vmm-present)
├── feeds.toml                                      # 上游 SoC 公共仓引用
├── dts/nx819j.dts                                  # 实机校验硬件 DT (8x Oryon MPIDR, GICv3.1 stride 0x20000, RAM@0x8C0000000)
├── configs/
│   ├── nx819j_ios27_defconfig                      # 默认配置：iOS 27.0.1 (24A446, iPhone17,2, arm64e, xnu-12377)
│   ├── nx819j_ipados27_defconfig                   # 平板配置：iPadOS 27.0.1 (24A446, iPad17,3, arm64e)
│   └── nx819j_ipados17_defconfig                   # 兜底基线：iPadOS 17.7.11 (21H461, arm64 4K, xnu-10063)
├── fixtures/
│   └── fileset-24A446-iphone17-symbols.json        # iPhone17,2 (fa07057b...) 全量 2,469 函数 + 237 数据 + AMFI 栈位宽锚点表
├── scripts/
│   └── port_24a446_iphone17.py                     # iPad17,3 -> iPhone17,2 (24A446) 253-Kext GOT 双射与全量符号迁移器
├── patches/xnu-12377/
│   ├── series                                      # XNU 12377 补丁序列
│   ├── nx819j-early-ramoops-map.patch              # _start 2MB 清零、Non-Cacheable KVA 映射 ramoops/GOP、页表刷缓存与早期异常转储
│   ├── nx819j-ramoops-console.patch                # 全程无锁 ASCII ramoops 控制台、GOP 2x 缩放实时终端 (VM_WIMG_WCOMB) 与 AMFI 栈常量
│   ├── nx819j-darwin27-userspace-abi.patch         # iOS 27 (24A446) 0x100 字节 posix_spawnattr 转换、lockdown_mode sysctl 与守护进程退出日志
│   └── nx819j-platform-sleep.patch                 # 满足 ArmCpu.cpp 对 arm64_platform_sleep_hook 的非弱符号引用
└── profiles/os/ios-27.0.1-24A446/                  # iPhone 16 Pro Max (iPhone17,2 / D94AP) OS Profile
```

---

## 2. 云端并行构建（GitHub Actions）

Workflow `.github/workflows/build-unixnu-nx819j.yml` 已实现 **Linux (UEFI 引导包) + macOS-26 (Xcode 26 XNU 内核) 完全并行构建**（约 6–8 分钟完成）：
1. 在 GitHub Actions 手动触发 **`Build UniXNU (NX819J SM8975)`**（默认 `os_profile=ios-27.0.1-24A446`, `build_package=true`, `build_kernel=true`）。
2. 构建完成后直接下载开箱即用产物 **`unixnu-nx819j-esp-ready-ios-27.0.1-24A446`**，解压覆盖至 `efi_esp:\EFI\UniXNU\`。

---

## 3. 本地 IPSW 准备（Stage 2 制作 `ios_userdata` 根镜像必需）

- **目标固件**：`iPhone17,2_27.0.1_24A446_Restore.ipsw`（iPhone 16 Pro Max，`12,314,041,166` 字节 ≈ 11.47 GiB）
- **官方直链**：`https://updates.cdn-apple.com/2026FallFCS/3741bcd4-e0a6-43a7-bac1-74f363efb9ab/iPhone17,2_27.0.1_24A446_Restore.ipsw`
- **SHA-256**：`2b846dfd495f17eb074dacc6d892529df7f18587afdf930645747cd42286f538`

---

## 4. 真机启动与免拆机黑匣子排错

1. 在 `BootMenu.efi` → `USB Mass Storage` → `Quick RW: efi_esp` 将产物拷入 `\EFI\UniXNU\`。
2. 退出 MSC 后进入 `Volumes & EFI Browser` → `[FAT ] efi_esp` → 启动 `\EFI\UniXNU\UniXNU.efi`。
3. 屏幕顶部会依次绘制 **红 (`_start`) → 黄 (Stage 5) → 青 (`MMU+PAC ON`) → 绿 (`arm_init`)** 进度条并切换为 2x 缩放白字控制台。
4. 重启回到 `BootMenu.efi` 后，可直接点 `[DBG] Hardware & Ramoops Diag` → `Ramoops Crash Log` 屏显查看，或在 `Superfastboot` 执行 `fastboot fetch ramoops dumps/ramoops.bin` 秒抓完整纯文本内核日志。
