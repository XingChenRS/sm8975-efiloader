# UniXNU Format-2 Device Tree & Profile for RedMagic 12 (`NX819J`, SM8975)

> **实时适配进度、故障复盘与接力路线图**：请优先阅读 [../../docs/BRINGUP_STATUS.md](../../docs/BRINGUP_STATUS.md)。  
> **Stage-2 (`launchd`/`SpringBoard`) 故障树与 SM8975 GPU 跨代实证知识库**：见 [../../docs/UNIXNU_STAGE2_TO_GPU_KB.md](../../docs/UNIXNU_STAGE2_TO_GPU_KB.md)。

本目录为 RedMagic 12 (`NX819J`, Qualcomm SM8975 / Hawi) 的 **UniXNU Format-2** 设备配置，配合根仓库 `BootMenu.efi`（`SfbMemFixupLib` + `ramoops@0xD7D00000`）与 LUN4 `efi_esp` / LUN0 `ios_userdata` (64 GiB) 使用，**无需重写 Mu-Silicium UEFI 或修改 Android `boot.img`**。

---

## 1. 目录结构与补丁说明

```text
unixnu/nx819j/
├── board.toml                                      # Format-2 板级配置 (iOS 27 iPhone17,2, 6 GiB RAM, Gunyah SPI-IPI, Plan C 看门狗)
├── feeds.toml                                      # 上游 SoC 公共仓引用
├── dts/nx819j.dts                                  # 实机校验硬件 DT (8x Oryon MPIDR, GICv3.1 stride 0x20000, 6 GiB RAM@0x8C0000000)
├── configs/
│   ├── nx819j_ios27_defconfig                      # 默认配置：iOS 27.0.1 (24A446, iPhone17,2, arm64e, xnu-12377)
│   ├── nx819j_ipados27_defconfig                   # 平板配置：iPadOS 27.0.1 (24A446, iPad17,3, arm64e)
│   └── nx819j_ipados17_defconfig                   # 兜底基线：iPadOS 17.7.11 (21H461, arm64 4K, xnu-10063)
├── fixtures/
│   └── fileset-24A446-iphone17-symbols.json        # iPhone17,2 (fa07057b...) 全量符号 + _vnop_*_desc + AMFI 栈位宽锚点表
├── scripts/
│   ├── port_24a446_iphone17.py                     # iPad17,3 -> iPhone17,2 (24A446) 253-Kext GOT 双射 + _thread_tid 自动锚点注入
│   ├── prepare_stage2_macos.py                     # SM8975 ShengUfs (Bank2 SMMU + Hibern8 0x18)、GopFramebuffer 与 fileset 布局适配
│   └── build_nx819j_legacy_display_27.py           # iPhone17,2 IOMobileFramebufferLegacy (含纯虚基类 PAC 修正) + Stage-3 电池/硬件探针
├── patches/xnu-12377/
│   ├── series                                      # XNU 12377 完整 12 补丁序列
│   ├── nx819j-early-ramoops-map.patch              # _start 2MB 清零、L1[56/57] Non-Cacheable KVA ramoops/GOP 与早期异常转储
│   ├── nx819j-ramoops-console.patch                # 全程无锁 ASCII ramoops 控制台与 GOP 2x 缩放实时终端
│   ├── nx819j-darwin27-userspace-abi.patch         # iOS 27 (24A446) 0x100 字节 posix_spawnattr、lockdown_mode sysctl 与退出日志
│   ├── nx819j-platform-sleep.patch                 # ArmCpu arm64_platform_sleep_hook 非弱符号
│   ├── source-storage-runtime.patch                # bsd_init() 挂起 native_source_storage_start()
│   ├── nx819j-ios27-stage2-bringup.patch           # 47-bit T0SZ_USER、16-bit ASID、4K->16K dyld pager、bindfs_vget、SIGP 恢复
│   ├── vmwait-dyld-pager-source-release.patch      # 防止 16K dyld fixup 缺页死锁
│   ├── nx819j-autoloop-watchdog.patch              # Plan C: panic_spin_forever PSCI 热复位 + 活动感知里程碑看门狗
│   ├── nx819j-kernel-stack-alignment.patch         # stack.c 32 KiB 含护卫页栈对齐 + unixnu_kernel_stack_shift (根治 AMFI err 14)
│   ├── nx819j-oryon-19m2-rtclock.patch             # SM8975 19.2 MHz absolutetime_to_microtime 防截断漂移
│   ├── nx819j-scanout-writecombine.patch           # 强制 0xF8C60000..0xFB760000 帧缓冲走 Write-Combine (70-100× 提速)
│   └── nx819j-bootstrap-tables-16g.patch           # 18 页引导页表 + 16 GiB ZONE_MAP_VA_SIZE 支撑 6-10 GiB RAM
└── profiles/os/ios-27.0.1-24A446/                  # iPhone 16 Pro Max (iPhone17,2 / D94AP) OS Profile
```

---

## 2. 云端并行构建与全自动自迭代（Plan B + Plan C）

Workflow `.github/workflows/build-unixnu-nx819j.yml` 已实现 **Linux + macOS-26 完全并行构建**（热缓存 ~6.5–8 分钟）：
1. 触发 **`Build UniXNU (NX819J SM8975)`**（默认 `os_profile=ios-27.0.1-24A446`, `build_package=true`, `build_kernel=true`），下载产物 **`unixnu-nx819j-esp-ready-ios-27.0.1-24A446`**。
2. 在 Superfastboot 下通过 [`tools/sfb_autoloop.py`](../../tools/sfb_autoloop.py) 一键推送并远程拉起（免手动进 MSC）：
   ```powershell
   python tools/sfb_autoloop.py push-dir dist\unixnu-esp-ready-stage2-r11\EFI\UniXNU \EFI\UniXNU
   python tools/sfb_autoloop.py boot
   python tools/sfb_autoloop.py wait-ramoops --timeout 120 -o dumps/unixnu_r11_ramoops.txt
   ```
3. 仅改启动参数可 0.8 秒单文件热推 `unixnu.toml`；异常或 Panic 会由 Plan C (`nx-panic-reboot=2`) 自动热复位回 Superfastboot 供 PC 拉取完整 `ramoops`。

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
