# SM8975 (`NX819J`) Linux & UniXNU 适配进度总账、故障复盘与接力手册 (`BRINGUP_STATUS.md`)

> **最后更新**：2026-12-06（分支 `multiboot-dev`）  
> **维护目的**：集中记录 **主线 Linux 7.4+** 与 **UniXNU (iOS 27 `24A446`, `iPhone17,2`, `arm64e`)** 双线适配的当前实测状态、已修复/未修复问题、底层根因分析、硬核避坑经验与提交台账，便于跨会话查账与无缝接力。

---

## 1. 全局进度总览 (Executive Summary)

| 子系统 / 路线 | 当前阶段 | 实机验证里程碑 | 当前阻塞点 / 下一动作 |
| :--- | :---: | :--- | :--- |
| **UEFI 引导与诊断底座**<br>(`BootMenu.efi` + `sfb_fetch.py`) | **已稳定闭环** | 4K UFS 6-LUN 读写、USB MSC 热刷新、`SfbMemFixupLib` (8.7 GiB TZ DDR 合并 + `MemoryAttribute`)、`hwdiag`、`ramoops@0xD7D00000` 25 MiB/s 秒抓 | 持续作为双系统免拆机调试底座 |
| **无损分区与大容量存储**<br>(`LUN4` + `LUN0`) | **已实机落盘校验** | • **LUN4 尾区 (`plan_multiboot_gpt.py`)**：`efi_esp` (512 MiB) + `alt_os` (1981 MiB) 已刷入实机工作<br>• **LUN0 扩容 (`plan_lun0_ios_gpt.py`)**：`userdata` (147.94 GiB) + `ios_userdata` **`64.00 GiB`** (`LBA 44247808..61025023`) 已刷入实机（`dumps/gpt0_ios64g_live.bin`）<br>• **`SHNGROOT v2` 根镜像**：`dumps/ios_userdata_shngroot.img` (15.25 GiB) 已通过 EDL 直刷写入 `ios_userdata`，且 `OS.vroot`/`SystemOS.vroot` 与 CI `VerifiedRoot` 逐字节 SHA-256 100% 一致 | 等待 Stage-2 CI 出包直接实机挂根首启 |
| **主线 Linux 适配**<br>(`7.4.0-rc5`, `hawi-redmagic-nx819j.dts`) | **已进内核 (`10.62s`)** | EFI Stub 启动、`efifb0` earlycon、`pstore/ramoops`、PSCI v1.1、GICv3.1 (`988` SPI + `1024` ESPI)、8 核 Oryon SMP、19.2MHz Arch/MMIO Timer、SMEM 全部就绪 | 收敛 `10.62s` 处 `pmic-spmi 1-0d` 与 `qcom-rpmh-regulator` 超时调压掉电；调通 initramfs RNDIS/屏显 shell |
| **UniXNU 适配**<br>(`ios-27.0.1-24A446`, `iPhone17,2`, `arm64e`, `xnu-12377`) | **Stage-2 首份绿灯出包 (`47638137952`) — 待实机首测** | • **Stage-1**：跑穿 `corecrypto` → `IONVRAM` → `AppleImage4` → `AMFI` → `Sandbox` / `vnguard` → BSD → `apfs v3288.2.1` → **8 核 Oryon PSCI 全部上线** → 干净停在 `Waiting on IOMedia UUID E3F4AED0-...` (`dumps/unixnu_run3_ramoops.txt`)<br>• **Stage-2 CI 绿灯** (`47638137952`, `840276a`)：完整编译并打包 `ShengUfs` + `SourceStorage` + `VerifiedRoot` + 42 GiB `scratch-data.img` (`UUID=20D748F7-...`) + `owner-trust.bundle` (`[3821, 130, 34]`) + `LegacyDisplay` (`IOMobileFramebufferLegacy` GOP 120Hz) → 已落盘至 `dist/unixnu-esp-ready-stage2/EFI/UniXNU/` 且 `kernel.macho.vroot` 与真机 EDL 已刷入的 `OS.vroot`/`SystemOS.vroot` 100% 校验一致 | 将 `dist/unixnu-esp-ready-stage2/EFI/UniXNU/` 拷入 `efi_esp` 实机上电试跑，进入 Superfastboot 拉 `ramoops` 验证挂根与 `launchd`/`SpringBoard`；后续路线与 GPU 调研见 [`UNIXNU_STAGE2_TO_GPU_KB.md`](UNIXNU_STAGE2_TO_GPU_KB.md) |

---

## 2. UniXNU (`ios-27.0.1-24A446` / `iPhone17,2` / `arm64e`) 详细台账

### 2.1 实机已验证通过的启动链路（Stage-1 零 Panic 通关，证据见 `dumps/unixnu_run3_ramoops.txt`）
1. **汇编早启 (`start.s`)**：`DarwinBoot.efi` 在 `0x8C0000000` 连续大内存块分配 `2 GiB` 窗口移交 `_start` → 构建 `_bootstrap_pagetables` → 开启 `SCTLR_EL1_DEFAULT`（MMU + I/D-Cache + `arm64e` 四路 QARMA3 PAC 硬件鉴权）→ 跳入 C 函数 `arm_init()`。
2. **内核主干 (`arm_init` → `machine_startup`)**：
   - `arm_slide_rebase_and_sign_image()` 完成 `MH_FILESET` 链式重定位与虚表 PAC 签名；
   - `arm_vm_init()` 接管 `493,513` 个空闲物理页（约 `1.9 GiB`），完成 `zone_init` 与内核子图初始化；
   - 枚举注册全部 8 颗高通 Oryon 核心（`processor 0..7`），初始化 `OSLog` / `Firehose` 与 swap 守护线程。
3. **安全与平台扩展阶段**：
   - `com.apple.kec.corecrypto`（Module v27.0）：**全部 17 项 FIPS POST 密码学自检 44ms 全数 PASSED**；
   - `IONVRAM`：成功挂载 `8192` 字节 CHRP NVRAM Proxy（`lockdown_mode = off`）；
   - `com.apple.security.AppleImage4`（v7.0.0）：MACF 策略挂载完成；
   - `com.apple.driver.AppleMobileFileIntegrity`（AMFI）：识别 `iPhone17,2`，进入 `AMFI: Booted in a VM` 并自动开启 Developer Mode；
   - `com.apple.security.sandbox` (Seatbelt) 与 `vnguard` 100% 加载成功；
   - BSD 内核主干（`MAC Framework`、`DLIL`、`Skywalk` 自检全过、`lo0` 网卡、`AppleFSCompressionTypeZlib`、`apfs v3288.2.1`）全部就绪；
   - **全部 8 颗 Oryon 核心 (`cpu_start() cpu: 0..7`) 通过 PSCI 唤醒上线运行**，零 Panic 干净停在 `Waiting on IOMedia UUID E3F4AED0-4454-4D5B-833C-E27E99C4F67B`！

---

### 2.2 已修复问题复盘（现象 → 根因 → 修复方案 → 提交）

| # | 故障现象 | 底层真实根因 | 修复方案与涉及文件 | 提交 SHA |
| :-: | :--- | :--- | :--- | :---: |
| **U1** | `DarwinBoot` 移交内核后无任何反应 | `DarwinBoot` 默认 `256 MiB` 窗口优先落入 `0x880000000` (761 MiB 块)，不在 DTS `memory@8c0000000` (4 GiB) 节点内 | `board.toml` 设置 `owned_memory_size = "0x80000000"` (2 GiB)，强制落入 `0x8C0000000` (7664 MiB 连续块) | `0afd6bd` |
| **U2** | 表面看似“卡在 Darwin 入口、完全抓不到 ramoops”，连改数版现象不变 | **四重盲区叠加**：<br>1. XNU `DT_PANIC_REGION` 只读 `/pram` 且并非实时控制台，`kernel.macho` 中甚至无 `ramoops` 代码；<br>2. `serial_init` 前任何 `panic()` 均走 `spinning forever...` 原地死循环，零字节落盘；<br>3. Stage 5 开启 MMU 后 `0xD7D00000` 与 GOP 未建 KVA 映射，后续无法打点，且普通缓存映射在强按电源重启时丢脏行；<br>4. `BootMenu.efi` 的 `SfbDiagUi.c` 过滤非打印二进制阶段号且只截取旧 Android 日志末尾 512 行 | 1. `_start` 入口将整块 2 MiB `0xD7D00000` 清零；<br>2. 在 `_bootstrap_pagetables` 用 **Normal Non-Cacheable (`MAIR 0x44`, `#0x605`)** 映射 `0xD7D00000` (`0xfffffff0c0100000`) 与 GOP (`0xfffffff10007a000`)，`arm_vm_init` 后无缝切换 `ml_io_map_wcomb`；<br>3. 接管 `LowExceptionVectorBase`、`locore.s` (`TPIDR_EL1==0` 早期异常转储 `ESR/ELR/FAR/LR/SCTLR`)、`panic_trap_to_debugger`、`kprintf` 与 `_cnputc` 全程写纯 ASCII 日志 | `45ccace`<br>`96a57a4` |
| **U3** | 早期实验补丁限制窗口后在 `arm_init` 静默死机 | 旧 `nx819j-bootstrap-window.patch` 将 `0x08000000` (128 MiB) **写回了 `[x20, BA_MEM_SIZE]`**，而 `kernel.macho` 自身展开即占 `89.4 MiB`，导致 `arm_vm_init` 内存枯竭 early panic | 删除对 `boot_args->memSize` 的覆写，保留完整 `2 GiB` 给 `arm_vm_init`（16 页 `_bootstrap_pagetables` 映射 2 GiB + 2 页调试区仅用 10 页） | `45ccace` |
| **U4** | 改用 UEFI `SCTLR_EL1` 后 `arm64e` 必崩 & Oryon SME 潜在陷入 | 1. 实机 `stage=5` 跑过了 `APIAKey..APGAKey` 初始化，证明 Gunyah EL2 放行 `HCR_EL2.APK=1`；旧 `nx819j-sctlr-uefi.patch` 误将 `EnIA/EnIB/EnDA/EnDB` 置 0，导致 `arm64e` 签名指针与 `PACIA/AUTIA` 失效；<br>2. Oryon 报 `SME=1`，`arm_sme_init(true)` 在 Gunyah EL2 未开 `TSM` 时会陷入 EL2 | 1. 恢复 `SCTLR_EL1_DEFAULT` (`0x00000000FC54793D`) 并在开 MMU 前对页表池执行 `dc civac` 刷缓存；<br>2. `board.toml` 加入 `enable_sme=0` 跳过早期 SME 初始化 | `45ccace` |
| **U5** | `locore.s` / `start.s` 编译报立即数越界 | ARM64 `add` 12 位无符号立即数上限为 `4095`，GOP 行跨度 `#4864` (`0x1300`) 超界 | 拆分为两条合法指令：`add x1, x1, #1, lsl #12` + `add x1, x1, #768` | `96a57a4` |
| **U6** | `corecrypto` (`0xfffffff00ab15578`) 与 `Sandbox` (`0xfffffff00a8f1484`) 先后报 `called an unmapped kernel function` | **全局根因**：上游 `XnuPrelink` 的 92 KB 人工核验表 `fixtures/fileset-24A446-symbols.json` 仅绑定在 `iPad17,3` (`38e6d9fa...`) 的 `kernelcache_sha256` 上；切到 `iPhone17,2` (`fa07057b...`) 时 `reviewed anchors = 0`，且 `T8140` 与 `T8132` 内联偏移导致 `Sandbox` 的 `_zone_id_require` 等槽位启发式匹配失败；同时内核缺少 4K 页 AMFI 栈校验符号 `_unixnu_kernel_stack_shift=15` | 1. 编写 `unixnu/nx819j/scripts/port_24a446_iphone17.py`，通过 253 个共享 Kext GOT 链式重定位双射 + `iPad17,3` 全量 `match_images()` 迁移，一次性生成并固化 **`2,469` 个函数 + `237` 个数据符号 + `1` 个 AMFI 槽位** (`fixtures/fileset-24A446-iphone17-symbols.json`)，已反汇编确认 `Sandbox` GOT `0xfffffff0083c2578` 精确绑定至 `_zone_id_require`；<br>2. 在 `arm_init.c` 导出 `unixnu_kernel_stack_shift = 15` | `5187fe8`<br>`8556d94`<br>`8782f1c`<br>`cd4b434` |
| **U7** | AMFI 等待 SEP/PMGR 死锁、Gunyah 下 8 核 IPI 死锁、iOS 27 用户态 ABI 不兼容 | 1. 无 `vmm-present=1` 时 AMFI 无限等待 `ApplePMGRNub`；<br>2. Gunyah EL2 拦截 `ICC_SGI1R_EL1`；<br>3. iOS 27 `24A446` `libsystem` 传入 `0x100` 字节 `_posix_spawnattr` 且强制读取 `security.mac.lockdown_mode_state_public` | 1. `board.toml` 补齐 `vmm-present=1`、`sleep-disabled=1`、`kern.maxvnodes=32768`、`kernel-ctrr-to-be-enabled=0`；<br>2. 确认 SM8975 GICv3 实现 `988` 个标准 SPI，启用 `armcpu-spi-ipi=1` + `armcpu-self-ipi=1`；<br>3. 合入 `nx819j-darwin27-userspace-abi.patch` (`psa_from_darwin26` + `lockdown_mode_state_public` + `hw.pagesize` 放行 + 关键守护进程退出原因日志) | `5187fe8` |
| **U8** | 屏幕停在彩条不滚字 & 打印 Panic 时触发 `_is_debug_ptr_in_ext_paniclog` 二次 Data Abort | 1. `PE_create_console` 默认进 `kPEGraphicsMode` 关闭了字符终端；<br>2. 在 `debug_log_init()` 之后手工补设 `gPanicBase` 导致 `panic_info == NULL` 空指针解引用；<br>3. `video_console.c` 默认用 `VM_WIMG_IO` 映射帧缓冲易触发非对齐异常 | 1. `pe_init.c` 强制 `32bpp + 2x 缩放 + kPETextMode` 点亮实时屏幕终端，并移除晚期的裸 `gPanicBase` 赋值；<br>2. `video_console.c` 强制使用 `VM_WIMG_WCOMB`（写合并） | `5187fe8`<br>`cd4b434` |
| **U9** | GitHub Actions 全量构建耗时长达 ~10 分钟 | Linux 任务（85s）串行阻塞 macOS-26 启动，且每次在 macOS 下载安装 1.6GB Homebrew `llvm` | 改为 Linux + macOS-26 完全并行 + 10s 轻量组装任务，并直接复用 Xcode 26 自带 `llvm-nm` | `45ccace` |
| **U10** | Stage-2 `LegacyDisplay` 构建在 `iPhone17,2` 报 `Slot 214 diversity mismatch`、`IOSurface` 匹配失败与 57 个 `weak_import` 符号/链式导入冲突 | 1. `iPhone17,2 (24A446)` 的 `IOMobileFramebufferLegacy` 虚表有 3 槽 (`214/216/257`) PAC diversity 与 `iPad17,3` 不同，`_native_legacy_surface_allocate` 有指令级细微偏移；<br>2. `BootLog`/`LegacyDisplay`/`RamBlock` 等引入 57 个跨驱动 `weak_import` 桩符号；若用 `__attribute__((weak))` 定义会令 `ld -fixup_chains` 发出 `DYLD_CHAINED_IMPORT`，触发 `kc_image.py` 拒绝 | 1. 新增 16-bit SipHash `solve_discriminator_name()` 自动求解差异槽并用带 6 个锚点的 `fileset_match.Matcher` 完成匹配；<br>2. 在 `LegacyDisplaySupport27.cpp` 以**强符号**补齐全部 57 个桩（Adreno fence 桩返回 `true` + 0/0 fence 避免 CPU GOP 扫描死等） | `2268939`<br>`7967e49`<br>`0e23bdd`<br>`368ed1b` |
| **U11** | Stage-2 `fileset_layout.py` 先后报 `Native __DATA_CONST` 与 `Native __DATA overlaps a retained segment` | Stage-2 引入 `ShengUfs`/`BootLog`/`LegacyDisplay` 后，native `__DATA_CONST` 与 `__DATA` 略超 `iPhone17,2` 原生段内到首个保留 kext 的预留缝隙 | 在 `prepare_stage2_macos.py` 中对 `fileset_layout.py` 注入双段向下借页：`__DATA_CONST` 从 `__PRELINK_TEXT` 尾端借 `0x4000`（并由 `fileset_segmented.py` 钳制 `SECT __text` 长度），`__DATA` 从 `__TEXT_EXEC..__DATA` 间的 1,936 KiB 空洞借 `0x4000`（保留所有 kext 原址与 `va - fileoff == cache.base` 不变），CI `47638137952` 全绿通关 | `f1c7857`<br>`840276a` |

---

### 2.3 UniXNU 未修复 / 待推进清单（接力路线图）

> **深度实证避坑与 GPU 跨代架构调研**：完整故障树与 SM8850/SM8750/SM8975 原生 Metal GPU 路线见 **[docs/UNIXNU_STAGE2_TO_GPU_KB.md](UNIXNU_STAGE2_TO_GPU_KB.md)**。

1. **【Stage 2 — 绿灯已出包，待实机首测】挂载 `ios_userdata` + 进 `launchd` / `SpringBoard` (GOP)**：
   - **已完成前置**：LUN0 64 GiB `ios_userdata` GPT 已实机刷入；`dumps/ios_userdata_shngroot.img`（15.25 GiB）已通过 EDL (`dumps/rawprogram0_ios_userdata_shngroot.xml`) 写入真机；CI **`47638137952`** 已产出完整绿灯 Stage-2 包至 **`dist/unixnu-esp-ready-stage2/EFI/UniXNU/`**，且已验证 `Payloads/kernel.macho.vroot`（1,152 B）内含的 `OS.vroot` (`d1febc15...`) 与 `SystemOS.vroot` (`8c8454c2...`) 与真机已刷入镜像 **100% 匹配（无需重刷 `ios_userdata`）**。
   - **当前实机测试动作**：将 `dist/unixnu-esp-ready-stage2/EFI/UniXNU/` 覆写进 `efi_esp:\EFI\UniXNU\` 实机拉起，等待 30–60s 后进 Superfastboot 抓 `ramoops`，重点核对：(a) `ShengUfs` `HC cap`（确认 UEFI 留 SDB 非 MCQ 且 `apps-smmu@0x02e00000` 接管成功）；(b) `SourceStorage` 挂起 `OS` + `SystemOS` + 首次落盘 42G `Data`；(c) `launchd` → `AppleKeyStore` → `backboardd` → `SpringBoard`（如遇 FP16 花屏则加 `ca-fb-8bit=1`）。
2. **【Stage 3 — 中断底座与人机交互】**：
   - **首要底座**：为 `ArmCpu` 补齐 **GICv3.1 ESPI (`INTID = 4096 + N`)** 支持——一举解锁 UFS (`ESPI 329`)、触控 (`ESPI 920`)、UART7 (`ESPI 899`) 及后续 GPU/GMU 全部 4 路中断 (`ESPI 364/144/368/369`)；
   - **触控与按键**：复用 `QcomGeniSpi` (`spi19 @ 0x01a80000`, 19.2MHz) + Synaptics TCM SPI（`IRQ = TLMM 158`, `RST = TLMM 66`, `vdd = L4B 1.8V`, `avdd = L14B 3.2V`，`TLMM = 0x0f100000`）+ GPIO 按键（`vol_up = TLMM 101`, 竞技键 `TLMM 188`）。
3. **【Stage 4 — 原生 Metal GPU 驱动 (`Adreno 850v2`, `chipid=0x44051401`)】**：
   - 已从 `images/vendor_boot_a.img` 实锤 SM8975 GPU 为 **`Adreno850v2` (`qcom,adreno-gpu-gen8-11-1`, `0x44051401`, `ubwc-mode=6`, 3-slice)**，与 SM8850 Adreno 840 (`0x44050a31`) / SM8750 Adreno 830 (`0x44050001`) 同属 Gen8 (`a8xx`) 家族；
   - **Stage-4A**：参考 `ShueiTsuki/data-a-live` (SM8850) 与 `lenzhang/UniXNU-xiaomipad8pro` (SM8750 Gunyah EL1)，先走 `NativeAdrenoABI v2` + `AdrenoMetal` + `metal2vulkan` + Mesa `Turnip a8xx`（离线用 `drm-shim` 校验全部 iOS 27 `QuartzCore` 着色器）；
   - **Stage-4B**：稳定后再将 `UniXNU/NativeMetal` (`pm4-a740`) 扩展为 `pm4-a850`，切换零 Vulkan/Turnip 纯原生 Metal 管线。

---

## 3. 主线 Linux (`7.4.0-rc5+` / `hawi-redmagic-nx819j.dts`) 详细台账

### 3.1 实机已验证通过的里程碑（证据见 `dumps/linux_ramoops2.txt`）
- GRUB ARM64 EFI 引导 `Image` + `hawi-redmagic-nx819j.dtb` + BusyBox initramfs 成功进内核；
- `earlycon: efifb0` 与 `ramoops@d7d00000` (`pstore` 控制台) 正常工作；
- PSCI v1.1 (SMC) 唤醒全部 8 颗 Oryon CPU，GICv3.1 识别 `988 SPIs + 1024 Extended SPIs`（每核 Redistributor 步长实测 `0x20000`）；
- `17810000.timer` (19.20 MHz MMIO timer)、ARMv8 PMUv3、SMEM (`82700000.smem`) 正常初始化，内核运行至 **`10.62s`**。

### 3.2 已修复问题清单
| # | 故障现象 | 根因 | 修复方案 | 提交 SHA |
| :-: | :--- | :--- | :--- | :---: |
| **L1** | `grub-mkstandalone` 启动报找不到 `/EFI/LINUX/Image` | standalone 镜像默认 `$root=(memdisk)` | 在 `grub.cfg` 开头增加 `search --no-floppy --file --set=root /EFI/LINUX/Image` | `0bc62f9` |
| **L2** | 内核启动无屏幕显示 | `defconfig` 中 `DRM_SIMPLEDRM` 为模块且缺内置大字体 | 将 `DRM`/`DRM_SIMPLEDRM`/`FB_SIMPLE`/`EFI_EARLYCON`/`FONT_TER16x32` 全部编译进内核 (`=y`) | `09cab32` |
| **L3** | initramfs 架构/体积问题 | 早期构建脚本依赖过重 | 切换为 `ubuntu-24.04-arm` 原生静态 `busybox-static` 最小调试 initramfs | `5ac3050` |

### 3.3 Linux 未修复问题与根因分析（下一步接力清单）
1. **【首要阻塞】`10.62s` 处 `pmic-spmi` / `qcom-rpmh-regulator` 超时 (`-110`) 与 `vreg_s1c_0p5` 调压掉电**：
   - **实机日志证据** (`dumps/linux_ramoops2.txt`)：
     - `[ 0.321035] pmic-spmi 1-0d: probe with driver pmic-spmi failed with error -5`（`pmic_arb_check_chnl_status_v8p5` 异常）
     - `[ 0.409537] qcom-rpmh-regulator 18900000.rsc:regulators-9: ldo1: could not find RPMh address for resource L1N_E1`
     - `[10.623655] qcom-rpmh-regulator 18900000.rsc:regulators-0/1/2: failed to read VOLTAGE ret = -110`
     - 紧接着执行 `vreg_s1c_0p5: Setting 300000-572000uV` 后日志截断（疑似低压轨误调或未引用 regulator 被关断导致 SoC/显示掉电）。
   - **修复方向**：
     1. 在 `.github/workflows/build-linux-hawi.yml` 的 `grub.cfg` 内核参数中补齐 **`regulator_ignore_unused`**（目前仅有 `clk_ignore_unused pd_ignore_unused`，漏掉了最关键的 `regulator_ignore_unused`！）；
     2. 对照原厂 `images/vendor_boot_a.img` 与 `images/dtbo_a.img` (DTBO #19)，在 `linux/dts/hawi-redmagic-nx819j.dts` 中将红魔 NX819J 未贴装或受 TZ 保护的公版 MTP SPMI 从机（`spmi 1-0d`）及 `regulators-9 (pm8010 L1N_E1)` 显式 `/delete-node/` 或 `status = "disabled"`。
2. **USB Gadget 网卡 (`g_ether`) 报 `couldn't find an available UDC` (`0.327s`)**：
   - **根因**：内置 `g_ether` 在 `0.327s` 抢先初始化时，`dwc3@a600000` 因等待 eUSB2/QMP PHY 供电尚未完成 probe。
   - **修复方向**：在 initramfs `/init` 脚本中待设备枚举完成后通过 `configfs` (`/sys/kernel/config/usb_gadget`) 动态绑定 `UDC` 拉起 RNDIS/NCM。
3. **后续外设点亮**：挂载 LUN4 `alt_os` (Arch Linux ARM rootfs)、导入 `tools/extract_qcom_fw.py` 提取的 `/lib/firmware/qcom/hawi/` 签名固件、移植 Synaptics TCM SPI 触控与 PCIe0 Fig (`17cb:1111`) Wi-Fi 7。

---

## 4. 硬核避坑准则 (Hard-Won Lessons for Maintainers)

1. **强制长按电源重启会导致未刷回 DRAM 的 CPU D-Cache 丢失 + 轻微单比特衰减**：
   - 早启黑匣子日志区（`0xD7D00000`）必须映射为 **Normal Non-Cacheable (`MAIR 0x44`)** 或 **Write-Combining + `dsb sy`**；切勿用普通 Write-Back 缓存且不刷 `dc civac`。
   - 切勿用 `VM_WIMG_IO` (`Device-nGnRnE`) 映射帧缓冲或字符串缓冲区，否则编译器生成的非对齐访问指令会直接触发同步 Alignment Fault。
2. **`BootMenu.efi` 的 Ramoops 屏显查看器特性**：
   - `SfbDiagUi.c` 只提取可打印 ASCII (`0x20..0x7E`) 且默认保留末尾 512 行。因此新内核在 `_start` 必须先把 `0xD7D00000` 清零并只写纯 ASCII 文本，否则会被上一次 Android/Linux 留下的几十万字节旧日志淹没。
3. **Gunyah EL2 (`CurrentEL = EL1`) 下的三大铁律**：
   - **PAC 可用且 `arm64e` 必须开**：SM8975 支持满血 QARMA3 PAC 且 Gunyah 放行 `AP*Key_EL1`，切勿关闭 `SCTLR_EL1` 的 `EnIA/EnIB/EnDA/EnDB`；
   - **SME 需早启关闭**：Oryon 硬件报 `SME=1`，XNU 需传 `enable_sme=0` 避免早期访问 `SMCR_EL1`/`SVCR` 陷入 Gunyah；
   - **核间中断走 SPI-IPI**：Gunyah 下 `ICC_SGI1R_EL1` 不产生核间中断，UniXNU `ArmCpu` 必须带 `armcpu-spi-ipi=1 armcpu-self-ipi=1`（SM8975 GICv3 已实锤支持 `988` 个标准 SPI，覆盖 `1008..1015`）。
4. **`XnuPrelink` 跨机型移植同一 Build (`24A446`) 的正确姿势**：
   - 绝不能只改 `profile.toml` 而不迁移 `fixtures/fileset-<build>-symbols.json`，否则会丢失百余个核心符号、`_vfs_smr` 及 AMFI 4K 栈修正位 (`_unixnu_kernel_stack_shift=15`)；利用共享 Kext 的 GOT 链式重定位做双射可一次性达成 99.9% 符号对齐。
5. **UFS 分区表写入安全红线**：
   - **严禁使用 `fastboot flash partition:0` 或 `partition:4`**！高通原生 `WriteGpt()` 会先清空整块 LUN！修改 LUN0/LUN4 分区表只允许通过 EDL `*_gpt_only.xml`（仅写头 6 扇区 + 尾 6 扇区）或 UEFI USB MSC 扇区级写入。
   - LUN0 `userdata` 原厂启用高通 UFS ICE 硬件内联加密 (`dm-default-key`) + `F2FS`，改小 `userdata` 后必须擦除 `metadata` 并在原厂 Recovery 执行一次 **Format Data** 重建加密文件系统，切勿在外部强行原地缩容密文分区。
6. **SM8975 TLMM 物理基址陷阱**：
   - 真实寄存器基址为 **`0x0f100000`**（上游 Linux 7.4 `hawi.dtsi` 正确值）；Android 下游 DT 写成 `0x0f000000` 是因为下游驱动内部硬编码加了 `+0x100000` 偏移，裸机/UniXNU 切勿照抄 `0x0f000000`。
7. **超大 RAW 镜像 (>4 GiB) 刷写 `ios_userdata` 请走 EDL 直写**：
   - Windows `fastboot.exe` 对 >2 GiB 原始镜像报 `std::bad_alloc`，而分片 Android Sparse (`CHUNK_DONT_CARE` 偏移跨 4 GiB) 易触发高通 ABL/Superfastboot USB 端点卡死；直接用 EDL `rawprogram0`（64-bit LBA 扇区直写，如 `dumps/rawprogram0_ios_userdata_shngroot.xml`）既稳又快（1–2 分钟写完 15.25 GiB）。

---

## 5. 近期关键提交账本 (Commit Ledger)

| Commit | 模块 | 摘要 |
| :---: | :---: | :--- |
| `09cab32` | Linux | 内置编译 `DRM_SIMPLEDRM` + `FB_SIMPLE` + `EFI_EARLYCON` + `TER16x32` 大字体 |
| `bdc47f9` | UniXNU | 补齐 `nx819j.dts` 8 核 MPIDR、19.2MHz 时钟、实测 `0x20000` GIC Redistributor 步长与 ADT 导出名 |
| `0afd6bd` | UniXNU | 将 `DarwinBoot` `owned_memory_size` 设为 `2 GiB` 以对齐 `0x8C0000000` DRAM 节点 |
| `45ccace` | UniXNU/CI | 恢复 `2 GiB` `memSize` 与 `arm64e` PAC `SCTLR_EL1`，实装非缓存 KVA `ramoops` 黑匣子/早期异常转储，并实现 Linux+macOS CI 并行构建 |
| `96a57a4` | UniXNU | 拆分 GOP `#4864` 行跨度立即数为合法 12 位 ARM64 `add` 指令（首轮打穿 `arm_init` 进 `corecrypto`） |
| `5187fe8` | UniXNU | 新增 `port_24a446_iphone17.py` 符号迁移器、Darwin 27 用户态 `posix_spawn`/`lockdown_mode` ABI 补丁、GOP 实时文本终端及 `vmm-present`/SPI-IPI 全局配置 |
| `8556d94` | UniXNU | 固化首版 `iPhone17,2` `24A446` 符号锚点表，并在接入 `SourceStorage` 前暂缓 `NativeRamBlock` |
| `8782f1c` | UniXNU | 在 XNU 内核导出 `_unixnu_kernel_stack_shift = 15` 满足 AMFI 4K 栈检查（实机跑穿 `corecrypto`/`IONVRAM`/`AppleImage4`/`AMFI` 至 `Sandbox`） |
| `cd4b434` | UniXNU/GPT | 升级全量 `2,469` 函数 + `237` 数据符号迁移（绑定 `Sandbox` `_zone_id_require`），修复 `_debug_putc` 空指针与 `VM_WIMG_WCOMB`，新增 `tools/plan_lun0_ios_gpt.py` 64 GiB iOS 分区规划器 |
| `038d3c8`..`4f03c8b` | UniXNU | 合入 Stage-2 全家桶：轮询 `ShengUfs` (`apps_smmu@0x02e00000`, `gcc-hawi`, `ios_userdata`)、`VerifiedRoot`、42 GiB `Data` seed、本地 `build_local_ios_userdata.py` 及 `LegacyDisplay` 构建器 |
| `2268939`..`7967e49` | UniXNU | 修复 `LegacyDisplay` iPhone17,2 PAC diversity (`slot 214/216/257`) 动态求解、补 `import shutil`、改用带锚点 `fileset_match.Matcher` 精准绑定 `IOSurface::allocate` |

### Stage-2 新增核心适配要点（SM8975 `ShengUfs` + `VerifiedRoot` + `IOMobileFramebufferLegacy`）
- **`prepare_stage2_macos.py` 自动修补 `ShengUfs` 四处 SM8550 硬编码差异**：
  1. `apps_smmu` 基址由 `0x15000000` (`0xd0000`) 改为 SM8975 的 **`0x02e00000` (`0x100000`, `arm,mmu-500`, `SID = 0x60`)**；
  2. `GccUfs.h` 寄存器偏移按 Linux 主线 `gcc-hawi.c` 修正（如 `AHB_ENABLE = 0x77028`）；
  3. `hostEnableInterrupt()` 保持纯轮询模式（屏蔽 `hc[0x24]`，不挂接 SM8550 的 `SPI 265`，完美规避 SM8975 `GIC_ESPI 329`）；
  4. `RootLayout.h` 与 `SourceStorage.cpp` 严格绑定 LUN0 Slot 12 **`"ios_userdata"`** (`LBA 44247808..61025023`)，物理隔离 Android `userdata`。
- **`build_nx819j_legacy_display_27.py`**：直接从 `iPhone17,2` `kernelcache.decompressed` 读取 `IOMobileFramebufferLegacy` 全部 379 个虚表槽位与 PAC 鉴别器并配对 `IOSurface` 分配接口，零冗余构建 `libNativeLegacyDisplay.late.a`。
- **`tools/build_local_ios_userdata.py`**：在 Windows 本地使用 `blacktop/ipsw` 解密 `images/iPhone17,2_27.0.1_24A446_Restore.ipsw` 中的 `OS` 与 `Cryptex1,SystemOS` AEA 镜像，流式校验 SHA-256 并打包 `SHNGROOT` v2 镜像直刷 `ios_userdata`。
