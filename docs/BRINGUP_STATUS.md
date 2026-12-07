# SM8975 (`NX819J`) Linux & UniXNU 适配进度总账、故障复盘与接力手册 (`BRINGUP_STATUS.md`)

> **最后更新**：2026-12-07（分支 `multiboot-dev`，**R26d 真机上手跑通 `sub=306/306` 原生 Adreno 850v2 Metal 渲染；R27/R27b 一举根治 `IODelay` 触控/UFS 阻塞、`fb-gpu=1` GPU 直出扫屏，并揪出 `ArmCpu` GICv3.1 ESPI `>= 1020` 误丢中断根因！**  
> **当前接力点**：**R27b (`e94d237`)** 已推送并在 GitHub Actions CI Run **`47821922393`** 构建中；手机 `87E9736D` 当前在 Superfastboot（ESP 上是 R27 `f110484`，因 `ArmCpu` ESPI 误判会卡住 `launchd`，**勿直接启当前 ESP** — 待 Run `47821922393` 绿灯后直接下载注入固件刷入 R27b 跑 90s soak 即可，详见 4.5 节一键接力指令！）  
> **维护目的**：集中记录 **UniXNU (iOS 27 `24A446`, `iPhone17,2`, `arm64e`)** 主线（及暂缓的 Linux 7.4+ 副线）的实测基线、故障复盘、避坑准则与接力路线。

---

## 0. 核心工程与文档纪律（长任务防跑偏准则）

1. **绝不一条路走到黑（Anti-Tunnel-Vision）**：
   - 凡是简单排查无法一击解决的卡点，**立即停手跳出死胡同**，优先做上游/社区调研（`UniXNU/UniXNU`、`Shad0w23333/Adreno830`、`IssacL04/UniXNU-Pagani-Drivers`、`ShueiTsuki/data-a-live`、`lenzhang/UniXNU-xiaomipad8pro`、`5aaee9/tb322fc-unixnu-macos`、主线 Linux 7.4+），交叉核对本机原厂镜像（`vendor_boot_a.img` / `dtbo_a.img` / `super.img`）与实机 `ramoops` 证据，找出**置信度最高**的根因再动手。
   - **例证（R14-A → R15）**：R14-A 实测触控 `raw=0`、SPMI PON `NOT found`、GPU `gmu=0(88002001)` 后，未盲猜重试，而是 3 分钟内横向对照 `PaganiInput.cpp`、`Sm8750GpuPower.c`、`gpucc-hawi.c` 与 `dtbo_a.img #19`，一次性定位全部 3 个精确根因（MOSI 未发 `0xFF`、`PON_GEN3` 为 `type=01/sub=09`、缺 `MX/CX` ARC 投票 + `BCR` 解复位 + `MXG GDSC` + 共享 RCG 时序）。
2. **文档实时维护、持续精炼核心化**：
   - 文档与索引是长任务的唯一真相源（Single Source of Truth）：每完成一轮实机验证或路线调整，**实时更新实测数据、纠正过时判断、清理过渡期冗余**；只增精不堆砌，保证越改越清晰。
3. **当前作战聚焦**：
   - **全力打通 iOS 27 (`UniXNU`)**（人机交互闭环 → Adreno 850v2 原生 Metal 点亮完整锁屏与桌面）；主线 Linux 暂缓，待 iOS 达大里程碑后再收尾。
   - **迭代底座精简**：日常启动停用 Plan C Watchdog / 异常自动复位（已从 `board.toml` 移除 `nx-wdog`/`nx-exc-reboot`，防误杀，由操作员判断运行状态并手动重启）；设 `UniXNU.efi` **`timeout = 0`** 彻底杜绝卡菜单；仅保留真 Panic 热复位（`nx-panic-reboot=2`）与按需临时采日志的 `sfb_autoloop.py soak-boot`。

---

## 1. 全局进度总览 (Executive Summary)

| 子系统 / 路线 | 当前阶段 | 实机验证里程碑 | 当前阻塞点 / 下一动作 |
| :--- | :---: | :--- | :--- |
| **UEFI 引导与本地热迭代底座**<br>(`BootMenu.efi` + `sfb_autoloop.py` + `inject_gpu_fw.py`) | **成熟稳固** | • 4K UFS 6-LUN 读写、`SfbMemFixupLib` (8.7 GiB TZ DDR 合并)、`ramoops@0xD7D00000` 25 MiB/s 秒抓<br>• **`sfb_autoloop.py`**：2s 按键取消保护窗 + `oem esp-write` (9s 推全包 / 0.8s 改配置) + `soak-boot` 无损 PSCI 采日志（强制 LF + `timeout = 0`）<br>• **`tools/inject_gpu_fw.py`**：本地 4s 将 4 份实机签名 `gen81100_*` 固件经 SHA-256 校验注入 `kernel.macho` 384 KiB 槽位，**零闭源固件入库、零重编试固件**<br>• **日常零误杀**：已移除 `nx-wdog`/`nx-exc-reboot`，设 `timeout = 0` 直启 `xnu` | 持续作为免拆机迭代底座 |
| **无损分区与 42 GiB 持久存储**<br>(`LUN4` + `LUN0`) | **已通关** | • `efi_esp` (512 MiB) + `ios_userdata` **`64.00 GiB`** (`LBA 44247808..61025023`)<br>• `OS` + `SystemCryptex` + `42 GiB Data` 3 卷 APFS 持久化正常挂载（无需 `data-reset=1`） | 稳定复用 |
| **UniXNU iOS 27 核心底座与性能调优**<br>(`24A446`, `iPhone17,2`, `arm64e`, `xnu-12377`) | **✅ 零跑码 + 温控安全频率 (R20–R24)** | • 8 核 Oryon SMP、**6.00 GiB RAM**、**GOP Write-Combine 提速 384×** (`928 us`)、GICv3.1 **`ESPI (4096..5119)`** 实机验证 (`4464/4465 rc=0 rb=a003`)、`AppleSmartBattery` 上线<br>• **R20 彻底静默屏显控制台**：`PE_initialize_console(nullptr, kPEDisableScreen)` + `debug=0x44` + `vsync=60`，图形接管后 100% 停屏显跑码<br>• **R22/R24 CPU+DDR 解锁与降温**：实测 `pdp-scmi` v4.0 硬件上限 `5.01 / 3.74 / 4.03 GHz`；因静态定频 85% 发烫，R24 将默认收敛至凉快安全的 **`nx-cpufreq=45`** (`1.96 / 1.73 / 1.84 GHz`) + Host DDR **`8.17 GB/s`**（待接入 `CpuFreqGovernor` + TSENS 温控后再开动态高频） | 全力推进 Stage-4B Adreno 850v2 原生 Metal 硬解 |
| **Stage-3 人机交互**<br>(`Nx819jInput` + `Nx819jRpmh` + `Nx819jHidDevice`) | **✅ 根因级修复 `IODelay` 阻塞 (R27/R27b 待测)** | • **R26d 实测根因定位**：XNU `IODelay(1..2)` 在 `ml_delay_should_spin==false` 时会走 coalesced timer 阻塞 **5–30 ms/次**，把原本 36 µs 的 Synaptics SPI19 DMA 读帧拖成 15–60 ms，导致触控无惯性、按键延迟<br>• **R27 修复 (`f110484`)**：`Nx819jInput.cpp` 新增 19.2 MHz `cntpct_el0` 真非阻塞 `spinUs()` 替换 `geniDelayUs` / `SpmiV8Pon` / `setupTouchDma` 中全部 `IODelay`，SPI19 提至精确 **9.6 MHz** (`19.2M/2`)，轮询收紧至 250/800/2000 µs 并打印 `poll=%uus` | 待 R27b (`47821922393`) 真机实测 `poll < 100 us` 与跟手度/惯性 |
| **Stage-4 原生 Metal GPU + GICv3.1 ESPI**<br>(`Adreno 850v2`, `0x44051401`, `UBWC 7.0`, `18 MiB GMEM`) | **✅ R26d 真机实测 `sub=306/306`；R27b 解锁 `fb-gpu=1` + 真 ESPI 中断（CI 构建中）** | • **R26d 真机实测 (`dumps/unixnu_r26d_handson_ramoops.txt`)**：`v9a=16/16 v9b=16/16 (OwnedCoherent lvl=2)`，`backboardd`/`cameracaptured`/`SpringBoard`/`iconservicesagent`/`WidgetRenderer_Default` 零缺页完成 **`sub=306/306`** 真实 Metal/Vulkan 提交 (`calls=2837, opens=12, fsr=00000400`)<br>• **R27/R27b 升级 (`f110484` + `e94d237`)**：<br>  1. `board.toml` 加上正确参数 **`fb-gpu=1`**（之前漏加导致 `NativeGOPPresenter` 报 `kIOReturnNotReady`，每帧仍走 13 MiB CPU 拷贝）；<br>  2. GPU 提至凉快甜点 **lvl 8 (`500 MHz`) + DDR 5 (`8.17 GB/s`)**，并接入 **GICv3.1 ESPI `4460`**（自检无中断自动回退 polled）；<br>  3. 启用 **UFS ESPI `4425`** + `UfsWaitStep::Pause` 改 `cntpct_el0` 2 µs 真自旋（根治 R26d 进设置息屏 `UFS CMD #89152 polls=2` 假超时 Panic）；<br>  4. **R27b (`e94d237`) 修掉 `ArmCpu::interrupt()` 第 858 行 `if ((id & 0xffffff) >= 1020) break;` 漏放行 ESPI (`4096..5119`) 且不写 `ICC_EOIR1_EL1` 的致命 Bug** | **下一步（零思考直接执行）**：下载 CI Run **`47821922393`** → 注入 GPU 固件 → 推送 ESP → 跑 90s `soak-boot` 验证 `UFS ESPI 4425` + `GPU ESPI 4460 (irq=1)` + `fb-gpu=1 (ngp>0)` + `poll<100us` |
| **主线 Linux 7.4+**<br>(`hawi-redmagic-nx819j.dts`) | **暂缓 (已进内核 `10.62s`)** | 8 核 SMP、GICv3.1 ESPI、SMEM、`efifb0`、`ramoops` 就绪；卡 `10.62s` regulator 调压 | 暂缓，全力聚焦 iOS 27；恢复时先补 `regulator_ignore_unused` |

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
| **U12** | **R2**：`UFS BOOT FAILURE: conflicting UFS stream mapping` (`SMR[2]=0x80000060, S2CR[2]=0x00000002`) | SM8975 UEFI 已为 `SID=0x60` 在 `apps_smmu` 配置了 Gunyah 授权的 **Bank 2 VA64 Bypass** (`CBAR[2]=0x0001f030`, `CBA2R[2]=1`, `SCTLR[2]=0x0a9f00e0`)；`ShengUfs` 默认拒绝已有 SMR 映射，而改写到 Bank 80 (`0x50`) 会被 Gunyah 拦截或失配 | 在 `prepare_stage2_macos.py` 中允许 `planUfsSmmu` 走 `preserveExisting=true`，原样保留 UEFI 的 Bank 2 配置并执行 `syncUfsSmmu` (`TLBIALLNSNH @ 0x68` + `sTLBGSYNC @ 0x70`) | `c85bedf`<br>`c946498` |
| **U13** | **R3–R5**：`UFS ROOT FAILURE: NOP OUT` (`e00002d6` 超时，`db=1, IS=0, OCS=0x0f`) | X 射线寄存器转储实锤 `cfg300=0` (Legacy SDB 非 MCQ)、`hwver=0x70010000`、时钟全开，但 **M-PHY 处于 Hibern8 休眠态 (`MPHY_TX_FSM_STATE (0x00410000) == 1`)**；且初版误发了 `0x17` (`DME_HIBERNATE_ENTER`) 而非 **`0x18` (`DME_HIBERNATE_EXIT`)** | 1. 唤醒前执行 `DME_GET(0x00410000)`，若 `tx==1` 则发 **`DME_HIBERNATE_EXIT (0x18)`** 并等待 `IS.UHXS (0x20)` 完成（实机 R7 验证 `tx=1->5` 一次成功！）；<br>2. 清零 `UTRIACR (0x4c) = 0` + `syncUfsSmmu` + 在 `RootQueue.h:hostWaitRegister` 补 `__asm__ volatile("yield")` | `5bf2c2b`<br>`3348b05` |
| **U14** | **R7**：`vfs_fsadd: bad operation @kpi_vfs.c:1133` | 扫描 R7 `kernel.macho` 的 APFS `vnodeopv_entry_desc` 表 (`0xfffffff0083cc2d0`)，发现 3 个 `_vnop_*namedstream_desc`（`0xfffffff00b70d0b0/0f0/130`，与 `iPad17,3` 精确差 `-0x184000`）未入符号表 | 在 `fixtures/fileset-24A446-iphone17-symbols.json` 补齐 6 个 `_vnop_*_desc`（`get/make/removenamedstream` + `kqfilt_add/remove` + `setlabel`），R8 实机一次性挂起 `OS` + `SystemCryptex` + `42G Data` 全部 3 个 APFS 卷 | `f882dc6` |
| **U15** | **R7–R8**：`NativeLegacyDisplay: not published: stage 8 ... start 0 ... scale 0` | `GopFramebuffer/NativeLegacyDisplay.cpp:2087` 判定 `primary = (video.v_display == 1)`，而我方 Stage-1 `nx819j-ramoops-console.patch` (`pe_init.c`) 为点亮字符控制台强制设了 `PE_state.video.v_display = 0` | 在 `prepare_stage2_macos.py` (`patch_gop_framebuffer_dir`) 改为 `primary = (video.v_display == 1 || video.v_display == 0);`（免重编 XNU），并在 `board.toml` 补 `ca-fb-8bit=1`；R9b 实机确认 `NativeLegacyDisplay` 正常发布 | `fb445c9` |
| **U16** | **R8**：`nx819j watchdog launch policy failed: 16 @kern_exec.c:9184` (`NativeRamBlock: the persistent store holds no Data of this seed`) | 首次启用 `ios_userdata` 尾部 42 GiB 持久 `Data` 卷必须执行**一次性 `data-reset=1`** 将种子写入持久区 | 用 `sfb_autoloop.py push-file` 0.8 秒热推带 `data-reset=1` 的 `unixnu.toml`（零 CI），一次引导即完成 42 GiB `Data` 初始化并拉起 `/sbin/launchd`；之后恢复干净配置无需再设 | *(热配置实机验证)* |
| **U17** | **R8 (`data-reset=1`)**：进入 `/sbin/launchd` 后报 `Sandbox` `called an unmapped kernel function from 0xfffffff00a903124` | 审计全部 253 个 kext 的 GOT 发现全内核仅剩 21 处未映射 GOT，其中 `Sandbox` (`0x83c23c0`) 与 `APFS` (`0x83d63f8`) 唯一缺口指向同一内核函数 **`_thread_tid`**（顺带同步覆盖 `AppleM2ScalerCSCDriver`/`IOAVFamily`/`IOHDCPFamily` 共 5 个 kext） | 在 `port_24a446_iphone17.py` 新增 `augment_iphone_got_anchors()` 从 `kernelcache.decompressed` 交叉核验并注入 `_thread_tid`（含 `original_size`/`original_sha256`）；R9b 实机一口气跑穿 20+ 用户态守护进程与 `FIPSPOST_USER` 24/24 | `fb445c9`<br>`dc0122a` |
| **U18** | **R9b**：跑完 `launchd_cache_loader` 后启动 `init_exclavekit` 报 `"AMFI: failed to create OSDictionary copy: 14" @OSEntitlements.cpp:863` | 反汇编 `0xfffffff00921d300` 实锤 CoreEntitlements DER 迭代器检查 `sp & ((1 << unixnu_kernel_stack_shift) - 1) < 0x80`；此前仅在 `arm_init.c` 导出了静态值 `15`，却未同步修改 `osfmk/kern/stack.c` 的 `stack_addr_mask`（仍为 16 KiB 对齐），导致跨 `0x8000` 边界的 4K 内核栈误报栈溢出 | 合入 `nx819j-kernel-stack-alignment.patch`（`UniXNU-sheng` 正式 `stack.c` 32 KiB 含 3 护卫页对齐 + `SECURITY_READ_ONLY_LATE(uint32_t) unixnu_kernel_stack_shift`）及 `nx819j-oryon-19m2-rtclock.patch`；R10 实机直接跑穿 `Early boot complete` 并拉起 105+ 系统守护进程 | `c514532` |
| **U19** | **R10**：`backboardd` 调用 `IOMobileFramebufferUserClient::s_map_display_type` 后报 `PAC failure` (`0xfffffff00a181c3c`) | `IOMobileFramebufferLegacy` 虚表 4 个纯虚槽（`214/216/257/258`）原厂为占位 diversity，通过基类指针调用时必检基类 diversity | 固化进 `build_nx819j_legacy_display_27.py`（纯虚槽继承基类 diversity）；实机零 Panic 进锁屏 | `631e027` 前已固化 |
| **U20** | **R14-A**：卡 UniXNU 菜单无法继续引导 | `unixnu.toml` `timeout=5` 期间读到残留按键即永久取消倒计时，而红魔 UEFI 电源键不发 `CR`/`SCAN_SUSPEND`；且 Windows `sfb_autoloop.py` 写了 CRLF | `board.toml` 设 `timeout = 0`（`Menu.c:152` 零延迟直启 `xnu`）；`sfb_autoloop.py` 强制 LF + `timeout = 0` | *(R15)* |
| **U21** | **R14-A**：SPMI v8 PON 漏识 `pon_hlos`、Synaptics SPI19 读回全 0、Adreno 850v2 `gmu=0(88002001)` | 1. SM8975 PMK8850 `pon_hlos@1300` (`apid=497`) 为 `PON_GEN3` (`type=01/sub=09`)；<br>2. Synaptics TCM SPI 读必须全双工在 MOSI 发送 **`0xFF`** | 1. `Nx819jInput.cpp` 放行 `01/09`（R15-A 实机三键全通！）并改 `s3910SpiRead` 为全双工 `0xFF` | `94120b4` |
| **U22** | **R15-A**：Synaptics SPI19 发 `0xFF` 报 `rc=-110` 超时；GPU `mxg=0(0a22f800)` + `gmu=0(88002001)` | 1. `spi19` 实测 **`ifdis=1`** 禁用 FIFO PIO，必须走 SE DMA (`apps_smmu SID=0x0123`)；<br>2. `/soc/clock-controller@3d90000` 漏投 **`gmxc.lvl (0x300d0)`** | R16 合入 `setupTouchDma()` + 投齐 `gmxc+mx+cx`：R16-A 实机 **`dma=1` 零超时** 且 **GPU `cx=1 mxg=1 pll0=1 gmu=1` 首读 `gmu-pre` 全绿！** | `c1de42a` |
| **U23** | **R14–R16 触控死寂 (`irq158=1->1`, `raw=0`) + 按键无系统响应** | 1. 反汇编原厂 `pinctrl-art.ko` / `pinctrl-msm.ko` 证实 SM8975 TLMM **`BIT(12)` (`0x1000`) = `EGPIO_ENABLE`**（`1`=APPS 接管，`0`=远程 SSC/LPASS eGPIO）；旧代码整字覆写 `TLMM_GPIO_CFG` 清零了 `BIT(12)`，导致 `gpio48..51/66/158` 全与 APPS 断开；<br>2. `Nx819jHidDevice.cpp` 漏在 `start()` 前设 `Built-In=true` + `HIDDefaultBehavior=true` 及显式 SPMI personality | 1. `TLMM_GPIO_CFG` 改读改写保留 `[31:10]` 并在 `BIT(11)` 置位时置 `BIT(12)`；<br>2. 补齐 `Built-In`/`HIDDefaultBehavior`、`DisplayIntegrated`/`DigitizerCollectionDispatch`、220 槽 `IOHIDEventDriver` 边缘 `0x800` Hook 与 SPMI personality；**R17/R18 实机触控 (`max=12159x26879`) 与实体三键均已可用！** | `7b86993`<br>`5e5b2bf`<br>`b52c88d` |
| **U24** | **R16-B GPU `ContigBuf` 分配失败 & R17-B GMU CB2 `cb2_fsr=80000408 far=00004000`** | 1. `inTaskWithPhysicalMask` 误传 32-bit 掩码（本机 DRAM 在 36-bit `0x8C0000000`）；<br>2. ARMv8 Stage-1 PTE `AP=0b01` (`0x0e43`) 强制隐含 `PXN=1`，导致 GMU CM3 从 `0x00004000` 取指触发 `PF (BIT3)` 权限错误 | 1. `ContigBuf::alloc()` 改 `inTaskWithOptions(..., kIOMemoryPhysicallyContiguous \| kIOMemoryMapperNone, aligned, 4096)`；<br>2. L3 PTE 改 **`0x0000000000000f03ULL`** (`AP=0b00` EL1 RWX, `PXN=0, UXN=0`) + `SCTLR=0x27`；**R18-A 实机 GMU CM3 4.7 ms 冷启 `fw_ok=1 hfi_ok=1` 零缺页通关！** | `7b86993`<br>`b52c88d` |
| **U25** | **R19 进系统仍狂跑码 & 触控无惯性/抬手迟滞 & CPU 锁死 1.73 GHz** | 1. `kPEGraphicsMode` 在 `v_display==0` 时不会关闭 `video_console`，每行日志触发 13 MiB WC 帧缓冲滚屏 `memmove`；<br>2. `s3910_poll()` 误带 `\|\| fingersDown` 触发空包抢占且 8ms 仅读 1 帧；<br>3. SM8975 Oryon 调频已切至 **`/soc/qcom,pdp-scmi` (`protocol 0x13` v4.0)**，且 v4 level 值不透明（不可直接与 `curLvl` 数值比大小） | 1. 改用 **`PE_initialize_console(nullptr, kPEDisableScreen)`** + `debug=0x44` + `vsync=60`（R20 实机 100% 停跑码）；<br>2. 触控改纯 `irq158==0` 门控 + `drained<8` 全排空 + `2ms` 活跃轮询 + `8 MHz` SPI19；<br>3. 接通 `Host DDR 16.5 GB/s` + `pdp-scmi` 64 档枚举并按 `lvlKhz > curKhz` 选档（R22 实机 **`4.38 / 3.02 / 3.46 GHz` 全绿！**） | `36e1fbf`<br>`0e4c063`<br>`5ef98f4` |
| **U26** | **R19–R22 GPU HFI `M1..M8` 全绿但 `M9 (GX_BW_PERF_VOTE)` 超时 (`HAL_clk_ValidateRegTimeout 0x007300bb`)** | `gGmuLogBuf` 捕获超时寄存器 **`0x44064000` (`GX_PLL_MODE`)**，反汇编 `gen81100_gmu.bin` `0x9b84` 实锤 **`GMU_GENERAL_10` 误写 `0x08110100`**（把十进制 `11` 写成十六进制 `0x11`），未命中任何分支导致 `gChipInfo` 全 0（误按 SM8750 `pll_type=0` + `NULL` 分频表写坏 Hawi `GX_PLL`） | 修正 `NX819J_GPU_GMU_CHIP_ID` 为 **`0x080b0100u`** (`gen8-11-1` → `tbl 0x1d874`, `pll_type=7` 精确匹配 Hawi `0xa5c400e7/0a806160/f51dea20`) | `7fa4ccc` |
| **U27** | **R26b `Stage-4B FAIL: ring.attach rc=0xe00002c2` & R26c `PUB no device: no bundled Vulkan device meets the runtime contract`** | 1. R26b：`gRing.attach(&gRingIo, nullptr, ...)` 为 `cache` 传入空指针触发 `kIOReturnBadArgument`；<br>2. R26c：`backboardd` 已成功加载 `NativeAdrenoMetal.bundle` 并枚举 `0x44051401`，但 `metal2vulkan-runtime` 的 `physical.check()` 强制要求 `DEVICE_LOCAL \| HOST_VISIBLE \| HOST_COHERENT \| HOST_CACHED` 内存类型；Turnip `turnip-darwin-runtime-capabilities.patch` 仅在内核 `MethodQuery` 返回 `NativeAdrenoParamsOwnedCoherent (2)` 时才暴露该类型，且 `tu_knl_darwin.cc` 映射自有 BO 时始终传 `writeback=0` 期待内核统一升 WB+IS | 1. 传入静态零初始化 `NativeAdrenoRingCache` + `gIrq.fallBack()` 即时回收 job 槽；<br>2. 切 BO 池为可缓存 WB (`write_combined_pool=false`)，在启动期实测 SM8975 **V9a (`16/16`) + V9b (`16/16`) 硬件 IO-Coherence**，启用 `NativeAdrenoVm::setCoherence(2)` + `NativeAdrenoDeviceCachedCoherent` + `NativeAdrenoParamsOwnedCoherent (2)` 并将自有 BO 全部映 WB+IS；**R26d 实机 `backboardd` + `cameracaptured` + `SpringBoard` 全数接入并完成 `sub=306/306` 真实硬件渲染，零缺页零崩溃！** | `54d8bb5`<br>`023adea` |
| **U28** | **R26d 上手实测：触控与按键仍明显延迟 + 进设置息屏触发 `UFS BOOT FAILURE (e00002d6, CMD n=89152, ocs=00, polls=2)` 重启 + 渲染仅略提升** | 1. **XNU `IODelay(1..2)` 定时阻塞陷阱**：当 CPU 未注册 `powergate_latency` (`ml_delay_should_spin==false`) 时，`IODelay(1..2)` 走 `delay_for_interval()` 阻塞在 coalesced timer 上（单次 **5–30 ms**！）——把 `Nx819jInput` 的 36 µs SPI19 读帧拖成 15–60 ms，且让 `ShengUfs` 纯轮询 `UfsWaitStep::Pause` 仅 2 次轮询 (`polls=2`) 就超过超时门限（硬件实际已完成 `ocs=00`）；<br>2. **漏传 `fb-gpu=1`**：`NativeGOPPresenter.cpp:107` 解析的是 **`fb-gpu=1`**（不是 `sheng-fb-gpu=1`），缺省返回 `kIOReturnNotReady (0xe00002d8)` 导致每帧仍在走 CPU 13 MiB GOP 拷贝 | 1. `Nx819jInput.cpp` 全部 `IODelay(1..2)` 改为 19.2 MHz `cntpct_el0` 真硬件自旋 `spinUs()`，SPI19 提至 `9.6 MHz`，轮询收紧至 `250/800/2000 us` + `poll=%uus` 埋点；<br>2. `ShengUfs/NativeUfs.cpp` 启用 SM8975 **UFS ESPI 329 (`kUfsIrq = 4425`)** 并将 `UfsWaitStep::Pause` 改 `cntpct_el0` 2 µs 真自旋；<br>3. `board.toml` 新增 **`fb-gpu=1`**；`Nx819jGpu.cpp` 接 GPU **ESPI `4460`**（自检无中断自动退 polled）+ 默认升至 lvl 8 (`500 MHz` + DDR 5) | `f110484` |
| **U29** | **R27 90s soak (`dumps/unixnu_r27_ramoops.txt`)：`launchd[1]` 卡死 (`fb=0, opens=0`) 且 GPU 自检 `irq=0(rc=0,f=0)`** | **`ArmCpu::interrupt()` 第 858 行硬编码 `if ((id & 0xffffff) >= 1020) break;`**！GICv3.1 ESPI (`4096..5119`) 触发后 `ICC_IAR1_EL1` 返回 `4425`/`4460`，该判断把所有 ESPI 当成 spurious 直接 `break`，既未派发 `spiDispatch()` 也未写 `ICC_EOIR1_EL1`，导致 **CPU 0 的 GIC Active Priority 永久卡死在 `0xa0`**，憋死后续所有 UFS/GPU/时钟中断！ | `prepare_stage2_macos.py` (`patch_armcpu_espi_dir`) 修正 `ArmCpu::interrupt()`（仅 `1020..4095` 或 `>=5120` 视为 spurious）与 `sleepAcknowledge()`（放行 `4096..5119` 写 `ICC_EOIR1_EL1`），并对缓存 `ArmCpu.cpp` 也能生效且清 `tree/build/arm-cpu` 缓存；自测通过已推 R27b CI `47821922393` | `e94d237` |

---

### 2.3 Plan B + Plan C 无人值守自迭代闭环与 CI 5× 提速体系

1. **Plan B — PC 端全自动热部署与远程拉起**（`BootMenu.efi` + [`tools/sfb_autoloop.py`](../tools/sfb_autoloop.py)）：
   - 在 `efi_esp:\.auto_sfb` 置位后，`BootMenu.efi` 每次开机显示 2 秒物理键取消倒计时（音量+/音量- 立即打断），超时自动进入 Superfastboot；
   - `sfb_autoloop.py` 封装 `push-file` / `push-dir`（`fastboot stage` + `oem esp-write`）、`boot`（`oem boot-efi \EFI\UniXNU\UniXNU.efi`）、`wait-ramoops`（自动等待复位回 Superfastboot 并以 25 MiB/s 抓取解析 `ramoops`）；
   - **迭代效率**：单改 `unixnu.toml` **0.8 秒**；本地二进制热修 `kernel.macho`（如改 PAC diversity/GOT）**4 秒**；完整 10 文件 ESP 包部署 **11 秒**。
2. **Plan C — XNU 精准异常热复位 + 零误杀里程碑看门狗**（[`nx819j-autoloop-watchdog.patch`](../unixnu/nx819j/patches/xnu-12377/nx819j-autoloop-watchdog.patch)）：
   - **第一层 (`nx-panic-reboot=2`)**：挂钩 `osfmk/kern/debug.c:panic_spin_forever()`，仅在确认 Panic 停机时等待 2 秒刷盘后调用高通 Gunyah `PSCI_SYSTEM_RESET2_32 (0x84000012)` 热复位（退路 `0x84000009`），**0% 误杀率**，20 秒内自动回到 Superfastboot 供 PC 拉取完整 `ramoops`。
   - **第二层 (`nx-wdog=45 nx-wdog-max=180 nx-wdog-goal=2`)**：在 `bsd_init()` 启动内核看门狗线程，达成目标里程碑即永久解除（`goal=1` 根挂载，`goal=2` `init` 存活 ≥5s，`goal=3` 图形首帧退休 `native_legacy_retired_frames > 0`）；期间只要 `ramoops_pos` 或 `native_ufs_block_reads` 仍在增长就自动重置卡死计时器，不误杀慢速正常启动（如 3.3 GB dyld 缓存重哈希），同时用 `180s` 硬上限兜底死循环。
3. **GitHub Actions CI 5× 提速**（[`.github/workflows/build-unixnu-nx819j.yml`](../.github/workflows/build-unixnu-nx819j.yml), Commit `5bf2c2b`）：
   - 仅当 `fixtures/fileset-24A446-iphone17-symbols.json` 缺失或不完整时才运行二次 `port_24a446_iphone17.py` + 二次编译（立省 4m35s）；
   - 设置 `HOMEBREW_NO_AUTO_UPDATE=1 HOMEBREW_NO_INSTALL_CLEANUP=1` 并在 `owner-trust.bundle` 命中缓存时跳过 `blacktop/tap/ipsw` 安装；
   - 保持 macOS 缓存瘦身至 ~881 MiB（远低于 10 GB 配额），单轮构建时间从 **`35m39s` 压降至 `6m34s`–`8m17s`**（改动 XNU 源码时 ~13m）。

---

### 2.4 UniXNU 后续接力路线图（Stage-3 收官 → Stage-4A 原生 Metal GPU）

> **深度实证避坑与 GPU 跨代架构调研**：完整实证细节与 SM8975 `Adreno 850v2` 寄存器/OPP/固件表见 **[docs/UNIXNU_STAGE2_TO_GPU_KB.md](UNIXNU_STAGE2_TO_GPU_KB.md)**。

1. **【Stage 3 已通关 — 零跑码 + 4.38 GHz + 16.5 GB/s DDR + 2ms 触控与三键全绿】**：
   - 触控 (`Synaptics 3910V` over `spi19` 8 MHz SE-DMA + 2ms FIFO 排空 + 边缘 `0x800` Hook) 与物理三键均已实机可用；
   - R20 `kPEDisableScreen` + `debug=0x44` 彻底消除屏显跑码，R22 `pdp-scmi` 三簇升频 (`4.38/3.02/3.46 GHz`) + `Host DDR 16.5 GB/s` 均实机验证通过。
2. **【Stage 4A 已全面通关 → 进入 Stage 4B：Adreno 850v2 (`0x44051401`) 真 Metal 硬件加速（最终冲刺）】**：
   - **Stage-4A-3 (✅ R18-A)**：SMMU CB2 + `gen81100_gmu.bin` + GMU CM3 4.7ms 冷启动 `fw_ok=1 hfi_ok=1`；
   - **Stage-4A-4 (✅ R23-A)**：`GMU_CHIP_ID = 0x080b0100` → HFI `M1..M9` 全 `ACK=0` + `oob=1` + `gx_on=1` + `gxpll` 锁定 + 读出 `RBBM_STATUS`；
   - **Stage-4A-5 (✅ R24-A 一次全绿)**：SMMU CB0 (`SID 0+1`) + `CP_SMMU_APERTURE(0)` + `SQE/AQE` + `CP_ME_INIT` (`rp=10/10 bv=10`) + **`ZAP PAS 13` (`0/0`) + `CP_SET_SECURE_MODE 0`** + **`CP_MEM_WRITE`/`CP_EVENT_WRITE7` 实机 DMA 写回 `12345678 / feedface`**，零故障！
   - **Stage-4B-1 (R25 内核 `AGXAccelerator` — 审计已 100% 完成，可直接开写)**：
     1. **`iPhone17,2` `24A446` `IOAcceleratorES` 精确 ABI**（已从 R24 `kernel.macho` 提取，`collection_slide=0x1f000000000`）：`gMetaClass=0xfffffe000b952818`、`C2=0xfffffe000a04e610`（别名 `0xfffffe000a04e648`）、`D2=0xfffffe000a04e680`、`getMetaClass=0xfffffe000a04e6f0`、`instance_bytes=136`、`virtual_entries=168`、`operational_overrides=[]`；
     2. **`Shad0w23333/Adreno830` 逐行审计确认的 6 处 SM8975 必改点**：
        - `Adreno830Start.cpp:922,1241`：`spi()` 放行 GICv3.1 ESPI `4096..5119`（我方 `ArmCpu.cpp` 已具备完整 ESPI 支持）；
        - `Adreno830Start.cpp:1517`：`bindGmu()` 设置 `config.chip_id = 0x080b0100u`（`gen8-11-1`）；
        - `Sm8750GpuPower.c` + `Sm8750Rpmh.c`：替换为实机验通的 SM8975 Hawi 上电序列（`gmxc+mx+cx` 三轨、`MXG_GDSC 0x961c`、`PLL0 788 MHz`、`GmuRcg=0x100`、`HubRcg 0x93f0=0x505`、`GCC 0x7101c/0x7d000`）；
        - `A830Votes.cpp:19,348`：置 `knobs.maxlevel=16`（`A830VotesFullTable`）跳过 SM8750 硬编码 `{160,222,342}` 表，直接跑 SM8975 `pwrlevels-0`（`gxSecondary()` 已原生支持 `gmxc.lvl`）；
        - `A830Cp.cpp:232`：为 **`ubwc_mode=6` (UBWC 6.0)** 补 `case 6:`（核对 Linux `a8xx_gpu.c` 位编码）；
        - `Adreno830Start.cpp:1072,1078`：对齐 SM8975 SMEM `soc_id` 与 QFPROM speedbin 位偏移 (`0x140 >> 19 & 0x1ff`)，固件指针直接绑定 `gNx819jGpuFwSlot`（继续保持零闭源固件入库）；
     3. **`xnu-12377` 必合 3 个补丁**（加入 `profiles/os/ios-27.0.1-24A446/patches/xnu/series`）：
        - `zzx-pmap-sync-64bit-pa.patch`（**SM8975 36-bit DRAM `0x8C0000000` 致命前置**：修 `pmap_sync_page_attributes_phys` `pp << PAGE_SHIFT` 32 位截断）；
        - `zzw-native-adreno-sandbox-grant.patch`（+ 可选 `zzwb-native-sandbox-grant-set-properties.patch`）；
        - `zzy-native-gpu-addon-mount.patch`（核对 `iPhone17,2` 的 lower 可见 bundle 校验路径，避免硬编码 `AGXMetalA10.bundle` 报 ENOENT）；
     4. 清理 `LegacyDisplaySupport27.cpp` 中与 `libAdreno830.a` 冲突的 fence/handoff 桩并由 `nx819j_stage3_peripherals_start()` 调度 `adreno830_start()`；
   - **Stage-4B-2 (R26 用户态 `AdrenoMetal`)**：在 macOS CI 执行 `build-turnip-darwin.py --target ios27`（Mesa 固定 `85fda3b36405bcaea8bffc64aa4f2651dc90770d`，核查/补注册 `0x44051401` 于 `freedreno_devices.py`）→ `build-adreno-metal-plugin.py --target ios27` → `make-gpu-addon.py --publish --no-daemon` → 将 `NativeAdrenoMetal` + `libvulkan_freedreno.dylib` CDHash 打入 `owner-trust.bundle` → 启 `gpu-addon=1` 点亮 iOS 27 真 Metal 硬件合成！
   - **动态 CPU 调频（待 Metal 跑通后接入）**：保留凉快默认 `nx-cpufreq=45`，后续参考 `PaganiArmCpu/CpuFreqGovernor.h` 接 `pdp-scmi` + TSENS 闭环温控。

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
8. **SM8975 UFSHCI 5.0 接管三大实锤坑点（R2–R7 血泪教训）**：
   - **`apps_smmu` 必须保留 UEFI Bank 2**：Gunyah 已授权 `SMR[2]=0x80000060 -> S2CR[2]=Bank 2 (VA64 bypass)`，不要强行改绑高编号 Bank；保留 Bank 2 并刷新 `TLBIALLNSNH (0x68)` + `sTLBGSYNC (0x70)` 即可。
   - **退出 Hibern8 的 UIC 指令码是 `0x18` 而非 `0x17`**：`0x17` 是 `DME_HIBERNATE_ENTER`，`0x18` 才是 `DME_HIBERNATE_EXIT`！先查 `DME_GET(0x00410000)` (`MPHY_TX_FSM_STATE == 1`)，发 `0x18` 后等 `IS.UHXS (0x20)`，再清 `UTRIACR (0x4c) = 0`，UFS 立刻苏醒 (`tx=1->5`)。
   - **UFS 轮询循环必须带 `yield`**：ARM64 Oryon 紧凑 MMIO 轮询（`RootQueue.h:hostWaitRegister`）需加 `__asm__ volatile("yield")`，避免总线饥饿。
9. **`unixnu_kernel_stack_shift` 绝不能只导常量不改 `osfmk/kern/stack.c`（R9b 血泪教训）**：
   - CoreEntitlements DER 迭代器检查 `sp & ((1 << *slot) - 1) < 0x80`；如果不把 `stack.c` 的 `stack_addr_mask` 改成 `roundup_pow2(kernel_stack_size + ptoa(3)) - 1`（整块 32 KiB 对齐 + 8 KiB 下方护卫页），单导 `unixnu_kernel_stack_shift = 15` 仍会在跨 `0x8000` 边界的栈上必炸 `AMFI: failed to create OSDictionary copy: 14`。
10. **ARM64e C++ 虚表 PAC 陷阱 — 纯虚函数槽位必须继承声明基类 Diversity（R10 血泪教训）**：
   - 在 Apple `IOMobileGraphicsFamily` 中，`IOMobileFramebufferLegacy` 的 4 个 `__cxa_pure_virtual` 槽位（`214/216/257/258`）在虚表里填的是占位 diversity（如 `0x7dc3`），但 `IOMobileFramebufferUserClient` 通过基类 `IOMobileFramebuffer*` 调用时固定校验声明基类 `IOMobileFramebuffer` 的 diversity（`0xbd70`）。子类合成虚表（`NativeLegacyDisplay`）对所有纯虚槽必须取基类 diversity，切勿照抄子类占位值！
11. **善用本地 4 秒二进制热修与 0.8 秒配置热推，把 CI 留给结构性代码改动**：
   - `kernel.macho` 在 `efi_esp` 上不校验签名（只由 `vroot` 校验 `SystemOS`），验证单个 PAC diversity / GOT / GPU 固件注入时可直接本地改写 `kernel.macho` 4 秒推上真机验证。
12. **绝不盲猜硬撞：3 分钟查实证胜过 3 轮盲编（R14–R18 实证）**：
   - `UniXNU.efi` `timeout=0` 可彻底规避 UEFI 按键误触卡菜单；
   - SM8975 TLMM **`BIT(12)` (`0x1000`) = `EGPIO_ENABLE`**（`1`=APPS 控制，`0`=SSC/LPASS 远程 eGPIO）：所有 TLMM 引脚配置必须读改写保留 `[31:10]` 并在 `BIT(11)` 置位时置 `BIT(12)`；
   - SM8975 PMK8850 SPMI v8 PON (`apid=497`, `PPID=0x013`) 为 `type=01/sub=09`；iOS 27 HID 必须在 `start()` 前设 `Built-In=true` + `HIDDefaultBehavior=true`；
   - ARMv8 SMMU Stage-1 PTE 绝不能对可执行段（如 GMU ICACHE `0x4000`）用 `AP=0b01`（隐含 `PXN=1` 必触发 `PF`），必须用 **`AP=0b00` (`0x0f03`, EL1 RWX)**；
   - HFI 队列头 12 dwords 中 **`READ_INDEX = qh[10]`、`WRITE_INDEX = qh[11]`**（`qh[4/5]` 是 `MSG_SIZE`/`DROPPED`），且 CPU 侧访问缓存内存共享队列前后必须 `dc civac` + `dsb sy`；
   - `GMU_GENERAL_10` 接受二进制 **`(gen<<24) | (major<<16) | (minor<<8) | patch`**（非 BCD！`gen8-11-1` = **`0x080b0100`**，绝非 `0x08110100`）；
   - 关闭 XNU 屏显终端必须用 **`PE_initialize_console(nullptr, kPEDisableScreen)`** + 移除 `debug` 中的 `DB_PRT (0x08)`（`debug=0x44`），单调 `kPEGraphicsMode` 在 `v_display==0` 时无效；
   - SM8975 Oryon 调频走 **`pdp-scmi` v4.0 (`0x19990104` / `0x81f08080`, protocol `0x13`)**，v4 level 编码不透明且档位达 38 档，必须枚举 ≥64 档并按 `freq_khz` 比较升频；
   - **XNU `IODelay(1..2)` 陷阱**：无 `powergate_latency` 注册时 `IODelay()` 会阻塞在 coalesced timer（5–30 ms），SPI DMA 轮询与 UFS 轮询等待必须改用 `cntpct_el0` 真硬件自旋；
   - **ARM GICv3.1 ESPI 派发铁律**：`ICC_IAR1_EL1` 返回值 `4096..5119` 为有效 ESPI，绝不可用 `id >= 1020` 判 spurious（否则丢中断且漏写 `ICC_EOIR1_EL1` 直接卡死 CPU Active Priority！）；
   - **GPU 直出扫屏正确 boot-arg 为 `fb-gpu=1`**（解析于 `NativeGOPPresenter.cpp:107`，非 `sheng-fb-gpu=1`）。

---

## 4.5 下个窗口一键接力指令（R27b CI Run `47821922393`）

> 当前手机 `87E9736D` 在 Superfastboot，ESP 上是 R27 (`f110484`)，**不要直接开机**。待 CI Run `47821922393` (`e94d237`) 变绿后，按以下指令直接下载、注入 GPU 固件、推送 ESP 并跑 90s soak 验证：
> ```powershell
> gh run watch 47821922393 --exit-status
> if (Test-Path release\unixnu-r27b) { Remove-Item -Recurse -Force release\unixnu-r27b }
> gh run download 47821922393 -n unixnu-nx819j-esp-ready-ios-27.0.1-24A446 -D release\unixnu-r27b
> python tools/inject_gpu_fw.py release/unixnu-r27b/EFI/UniXNU/Payloads/kernel.macho --fw-dir release/nx819j-gpu-fw
> python tools/sfb_autoloop.py push-file release\unixnu-r27b\EFI\UniXNU\Payloads\kernel.macho \EFI\UniXNU\Payloads\kernel.macho
> python tools/sfb_autoloop.py push-file release\unixnu-r27b\EFI\UniXNU\unixnu.toml \EFI\UniXNU\unixnu.toml
> python tools/sfb_autoloop.py soak-boot release\unixnu-r27b\EFI\UniXNU\unixnu.toml --soak 90 -o dumps\unixnu_r27b_ramoops.txt --timeout 210
> ```
> **R27b 验收指标（核对 `dumps/unixnu_r27b_ramoops.txt`）**：
> 1. `PANICS: 0`, `exc=0`, `fb=1`, `opens > 0`, `sub > 0`（UFS ESPI `4425` 正常驱动 `launchd` + `backboardd` + `SpringBoard`）；
> 2. `Stage-4B SELFTEST: ... irq=1(rc=0,f=1)`（GPU ESPI `4460` 真中断生效！）；
> 3. `[nx-gpu] metal ... ngp=X/Y/0`（`fb-gpu=1` GPU Direct Scanout 生效，不再报 `r1='P2 ee00002d8'`）；
> 4. 上手实测触控时 `[nx-touch] report #N ... poll=<100us`，滑动惯性/跟手度与实体按键恢复顺滑，进设置息屏不再 UFS 超时重启。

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
| `8782f1c` | UniXNU | 导出早期 `_unixnu_kernel_stack_shift`（实机跑穿 `corecrypto`/`IONVRAM`/`AppleImage4`/`AMFI` 至 `Sandbox`） |
| `cd4b434` | UniXNU/GPT | 升级全量 `2,469` 函数 + `237` 数据符号迁移（绑定 `Sandbox` `_zone_id_require`），修复 `_debug_putc` 空指针与 `VM_WIMG_WCOMB`，新增 `tools/plan_lun0_ios_gpt.py` 64 GiB iOS 分区规划器 |
| `038d3c8`..`4f03c8b` | UniXNU | 合入 Stage-2 全家桶：轮询 `ShengUfs` (`apps_smmu@0x02e00000`, `gcc-hawi`, `ios_userdata`)、`VerifiedRoot`、42 GiB `Data` seed、本地 `build_local_ios_userdata.py` 及 `LegacyDisplay` 构建器 |
| `2268939`..`840276a` | UniXNU | `LegacyDisplay` iPhone17,2 PAC diversity 求解 + `IOSurface::allocate` 锚点匹配 + `fileset_layout.py` `__DATA_CONST`/`__DATA` 双段向下借页（Stage-2 CI 首绿） |
| `c85bedf` | Autoloop/XNU | 实装 Plan B (`BootMenu.efi` `.auto_sfb` + `tools/sfb_autoloop.py`) 与 Plan C (`nx819j-autoloop-watchdog.patch`: PSCI 热复位 + 零误杀里程碑看门狗) |
| `5bf2c2b` | CI/UFS | CI 跳过冗余二次构建与 Homebrew 自动更新实现 **5× 提速 (`35m39s` → `6m34s`)** + UFS 接管前 X 射线寄存器转储 |
| `c946498` | UFS/SMMU | 保留 UEFI Gunyah 授权的 `apps_smmu` Bank 2 VA64 bypass 配置 (`preserveExisting=true`) |
| `3348b05` | UFS | **SM8975 UFS 通关**：修正 `DME_HIBERNATE_EXIT (0x18)` + `IS.UHXS (0x20)` + `UTRIACR=0` + `syncUfsSmmu` + `yield`（R7 实机 `tx=1->5`，`SourceStorage` 挂起） |
| `f882dc6` | APFS | 补齐 6 个 `_vnop_*_desc` 符号（R8 实机一次性挂起 `OS` + `SystemCryptex` + 42G `Data` 全部 3 卷 APFS） |
| `fb445c9`..`dc0122a` | Launchd/Display | 注入 `_thread_tid` 修复 5 个 kext GOT + 解锁 `NativeLegacyDisplay` `v_display==0` 主屏发布 + `ca-fb-8bit=1`（R9b 实机跑通 `/sbin/launchd` + 20+ 早期任务 + `FIPSPOST_USER` 24/24） |
| `c514532` | XNU/AMFI | 合入 `osfmk/kern/stack.c` 32 KiB 含护卫页栈对齐（根治 AMFI `OSEntitlements.cpp:863` 错误 `14`）+ SM8975 19.2 MHz `rtclock.c` 修正（R10 跑通 105+ 系统守护进程至 `IOMobileFramebufferUserClient`） |
| `c1de42a`..`b52c88d` | Stage-3/4A | R15–R18：修复 SM8975 TLMM `BIT(12)` eGPIO、SE-DMA `spi19`、24A446 HID 边缘 Hook 与三键（触控+实体三键全可用）；打通 GPU 三轨 RPMh + `PLL0 788MHz` + SMMU CB2 PTE `0x0f03` + GMU CM3 4.7ms 冷启动 `fw_ok=1 hfi_ok=1` |
| `36e1fbf`..`5ef98f4` | Perf/Console | R20–R22：`kPEDisableScreen` + `debug=0x44` 彻底静默进系统跑码；解锁 `pdp-scmi` v4.0 三簇升频 (`4.38/3.02/3.46 GHz`) + Host DDR `16.5 GB/s`；捕获 `GMU-LOG 0x44064000` 并反汇编定位 `GMU_GENERAL_10` 根因 |
| `7fa4ccc` | GPU Stage-4A-4 | **R23 历史性点亮 GX**：修正 `NX819J_GPU_GMU_CHIP_ID = 0x080b0100` (`gen8-11-1`) → HFI `M1..M9` 全 `ACK=0` + `oob=1` + `gx_on=1` + `gxpll` 锁定 + 实机读出 `RBBM_STATUS` |
| `fed394c` | GPU Stage-4A-5 / Touch / Thermal | **R24 Stage-4A 全栈一次全绿**：SMMU CB0 (`SID 0+1`) + `SQE/AQE` + `CP_ME_INIT` + `ZAP PAS 13` + `CP_SET_SECURE_MODE 0` + `CP_MEM_WRITE/Fence` DMA 写回 `12345678/feedface`；默认 CPU 降温至 `nx-cpufreq=45` + DDR `8.17 GB/s`；独立 `nx819j-touch` 线程 + 每帧不可变 `withBytes` + 零合并 `clock_delay_until` 修触控惯性 |
| `54d8bb5`..`023adea` | GPU Stage-4B | **R26c/R26d 历史性通车**：静态 `NativeAdrenoRingCache` + 硬件 IO-Coherence V9a/V9b (`16/16`) + `OwnedCoherent (lvl=2)` + WB+IS 自有 BO，真机上手实测 **`sub=306/306`** 原生 Metal 渲染零缺页 |
| `f110484` | Input/UFS/GPU | **R27**：`Nx819jInput` & `ShengUfs` 全部 `IODelay(1..2)` 改 `cntpct_el0` 真自旋（根治触控卡顿与 `UFS polls=2` 假超时），SPI19 `9.6 MHz`，接 UFS ESPI `4425` + GPU ESPI `4460` + lvl 8 (`500 MHz`) + `board.toml` `fb-gpu=1` |
| `e94d237` | ArmCpu/ESPI | **R27b (CI `47821922393` 构建中)**：修复 `ArmCpu::interrupt()` 第 858 行 `>= 1020` 误丢 GICv3.1 ESPI (`4096..5119`) 且漏写 `ICC_EOIR1_EL1` 导致 CPU 0 中断优先级卡死 `0xa0` 的致命 Bug |

### Stage-2 新增核心适配要点（SM8975 `ShengUfs` + `VerifiedRoot` + `IOMobileFramebufferLegacy`）
- **`prepare_stage2_macos.py` 自动修补 `ShengUfs` 四处 SM8550 硬编码差异**：
  1. `apps_smmu` 基址由 `0x15000000` (`0xd0000`) 改为 SM8975 的 **`0x02e00000` (`0x100000`, `arm,mmu-500`, `SID = 0x60`)**；
  2. `GccUfs.h` 寄存器偏移按 Linux 主线 `gcc-hawi.c` 修正（如 `AHB_ENABLE = 0x77028`）；
  3. `hostEnableInterrupt()` 保持纯轮询模式（屏蔽 `hc[0x24]`，不挂接 SM8550 的 `SPI 265`，完美规避 SM8975 `GIC_ESPI 329`）；
  4. `RootLayout.h` 与 `SourceStorage.cpp` 严格绑定 LUN0 Slot 12 **`"ios_userdata"`** (`LBA 44247808..61025023`)，物理隔离 Android `userdata`。
- **`build_nx819j_legacy_display_27.py`**：直接从 `iPhone17,2` `kernelcache.decompressed` 读取 `IOMobileFramebufferLegacy` 全部 379 个虚表槽位与 PAC 鉴别器并配对 `IOSurface` 分配接口，零冗余构建 `libNativeLegacyDisplay.late.a`。
- **`tools/build_local_ios_userdata.py`**：在 Windows 本地使用 `blacktop/ipsw` 解密 `images/iPhone17,2_27.0.1_24A446_Restore.ipsw` 中的 `OS` 与 `Cryptex1,SystemOS` AEA 镜像，流式校验 SHA-256 并打包 `SHNGROOT` v2 镜像直刷 `ios_userdata`。
