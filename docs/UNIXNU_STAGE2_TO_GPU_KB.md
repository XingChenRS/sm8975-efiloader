# UniXNU Stage-2 (`launchd` / `SpringBoard`) 与 SM8975 (`Adreno 850v2`) GPU 实证知识库 (`UNIXNU_STAGE2_TO_GPU_KB.md`)

> **最后更新**：2026-12-06（分支 `multiboot-dev`）  
> **方法论**：严格区分 **[本机实测]**（NX819J 真机日志或本地原厂镜像提取）、**[上游实证]**（`UniXNU/UniXNU-sheng`、`UniXNU/NativeMetal`、`lenzhang/UniXNU-xiaomipad8pro`、`ShueiTsuki/data-a-live`、`UniXNU/LLM-Docs` 公开代码与实机报告）、**[推断/待实机验证]**。绝不凭主观臆断做架构决策。

---

## 一、Stage-2 启动链（挂载根卷 → `launchd` → `backboardd` → `SpringBoard`）故障树与避坑清单

基于 Stage-1 零 Panic 通关基线（[`dumps/unixnu_run3_ramoops.txt`](../dumps/unixnu_run3_ramoops.txt)，已跑穿 `corecrypto` → `IONVRAM` → `AppleImage4` → `AMFI` → `Sandbox` → `BSD/apfs` → 8 核 PSCI），进入 Stage-2 后依次经过 5 个关键闸门：

### 闸门 1：`ShengUfs` 接管 SM8975 UFSHCI 4.10 与 `apps-smmu`
| 检查项 | 证据等级 | 事实与潜在风险 | 实证对策 / 判定标准 |
| :--- | :---: | :--- | :--- |
| **控制器模式（SDB vs MCQ）** | **[上游实证]**<br>(`piano/docs/drivers/ufs.md`) | Qualcomm UEFI `UFSDxe` 在 SM8550/SM8750 上将 UFSHCI 留在 **Legacy Single Doorbell (SDB)** 模式（`CAP bit 29 = 0`, `MCQ_EN (0x300 bit 0) = 0`），而 Linux 主线才切到 MCQ。若 SM8975 UEFI 启用了 MCQ 或硬件去掉了 LSDBS，`ShengUfs` 会拒绝接管。 | 首启 `ramoops` 立即核对 `NativeUfs: HC cap=`：确认 `CAP bit 29 (LSDBS)=0`、`0x300 bit 0=0`、doorbell `0x58/0x78` 空闲、HCS ready。若 UEFI 留了 MCQ，需先研究切回 SDB 或补齐极简轮询 MCQ。 |
| **`apps-smmu` 接管 (`0x02e00000`, `SID=0x60`)** | **[本机实测]** + **[上游实证]** | 本机 `vendor_boot_a.img` 实测 `apps-smmu@2e00000` 大小 `0x100000`、`ufshc@1d84000` `iommus=<&apps_smmu 0x60>`。`piano`（SM8750 Gunyah EL1）实锤 Gunyah 允许 HLOS 将 SID `0x60` 写入 bypass 上下文槽。 | [`prepare_stage2_macos.py`](../unixnu/nx819j/scripts/prepare_stage2_macos.py) 已修补基址 `0x02e00000`、跨度 `0x100000` 与 `gcc-hawi.c` 时钟偏移；若 `planUfsSmmu` 报 `conflicting` 或权限陷入，先查 `IDR0/IDR1/IDR2` 打印值。 |
| **GICv3.1 `ESPI 329` 与纯轮询性能陷阱** | **[本机实测]** + **[上游实证]** | SM8975 UFS 中断为 `GIC_ESPI 329`（`0x149`），标准 `ArmCpu` 暂未支持 ESPI，因此当前已禁用 `hostEnableInterrupt()` 走纯轮询。`piano` 实测纯轮询每 128 KiB 读调用 `IODelay(2)` 在无 `armcpu-idle-latency-us` 时会退化为定时休眠，显著拖慢 3.3 GB dyld 共享缓存读取。 | Stage-2 首启**先求稳挂载不求快**；进桌面后按优先级补齐：(1) `armcpu-idle-latency-us` / `native-ufs-nap` 优化；(2) 给 `ArmCpu` 补齐 GICv3.1 ESPI（`INTID = 4096 + N`）一劳永逸解锁 UFS/触控/GPU/UART 中断。 |
| **Auto-Hibernate (`AHIT`) 挂死风险** | **[上游实证]** | 若 `CAP bit 23 (AUTOH8)=1` 且链路进入 Hibern8 而 `AHIT=0`，写 doorbell 永不完成。 | 首启阶段不启用 Hibern8；仅在 Stage-3 功耗优化阶段再引入 `native-ufs-ahit`。 |

### 闸门 2：`SourceStorage` + `VerifiedRoot` + 42 GiB `Data` APFS Seed + `SystemOS` Union
| 检查项 | 证据等级 | 事实与潜在风险 | 实证对策 / 判定标准 |
| :--- | :---: | :--- | :--- |
| **`SHNGROOT v2` 与 `VerifiedRoot` 校验** | **[本机实测]** | 本地 [`dumps/ios_userdata_shngroot.img`](../dumps/ios_userdata_shngroot.img)（15.25 GiB）的 `OS.vroot` (`d1febc15...`) 与 `SystemOS.vroot` (`8c8454c2...`) 已与 CI `VerifiedRoot` (`verification.json`) **逐字节 SHA-256 100% 吻合**，并已通过 EDL 直刷至 LUN0 Slot 12 `ios_userdata` (`LBA 44247808..61025023`)。 | 若 `SourceStorage` 报分区未找到，核对 `RootLayout.h` 与 `SourceStorage.cpp` 中分区名 `"ios_userdata"` 及 `board.toml` `[userdata]` LBA 范围。 |
| **`Data` 卷 UUID 与持久化 (`data-persist=2`)** | **[上游实证]** | `prepare_stage2_macos.py` 每次缓存未命中重新生成 `data-skip-setup-42g.dbr` 时会产出新的 APFS VolumeUUID，并同时写回 `nx819j_ios27_defconfig` 与 `$OUT_ROOT/.config`。若 `ios_userdata` 尾部残留旧的 `Data` 容器而 UUID 与新核不一致，会卡在等待 Data 卷。 | 首次启动前 `ios_userdata` 15.25 GiB 之后无有效 APFS `NXSB` 容器，`SourceStorage` 会自动从 `payload.img` 中的 `data-skip-setup.dbr` 初始化 42 GiB 可写 Data 卷。若换核后卡 Data UUID，可通过 EDL 将 `ios_userdata` 偏移 16 GiB 处清零 1 MiB 触发重建，或固定缓存的 `.dbr`。 |
| **3.3 GB 共享缓存 4K 重哈希耗时 & `vmwait` 死锁** | **[上游实证]**<br>(`data-a-live`, `sheng/porting.toml`) | 1. 苹果系统 dyld shared cache 按 16 KiB 页签名，4 KiB 页内核首次映射约需 ~9s（即使开了 ARMv8 SHA 指令）逐块校验，不是卡死。<br>2. `sheng` 在 `xnu-12377` 上踩过 `vmwait-dyld-pager-source-release.patch` 死锁（dyld pager 持着源页 busy 锁的同时对 16 KiB fixup 页的其余三个 4 KiB 分片缺页）。 | 1. 首启进入 `launchd` 后耐心等待 30–60 秒不要误判死机；<br>2. 若 `ramoops` 显示用户态刚进 `dyld` 就全核静默挂起，第一时间核查 `UniXNU` 上游 `xnu-12377` 是否已自带 `vmwait-dyld-pager-source-release.patch`。 |

### 闸门 3：`launchd` → `AMFI` / `TrustCache` / `AppleKeyStore` / `Watchdog`
| 检查项 | 证据等级 | 事实与潜在风险 | 实证对策 / 判定标准 |
| :--- | :---: | :--- | :--- |
| **`TrustCache` 与 `no-lc=1`** | **[上游实证]** | `owner-trust.bundle` 打包了原厂 `StaticTrustCache` + `Cryptex1,SystemTrustCache` + `Cryptex1,AppTrustCache`（3 个共 95,728 B）；`zzyc-owner-skip-launch-constraints.patch` 配合 `no-lc=1` 放行无 SEP/硬件签名的 Launch Constraints。 | `board.toml` 已配 `no-lc=1`、`aks=1`、`aks-sls=3`、`offline-key-events=1`。若 `launchd` 报 `AMFI: launch constraint` 或 `CS_KILL`，查 `nx819j-darwin27-userspace-abi.patch` 的关键守护进程退出日志（已内置打印）。 |
| **`AppleKeyStoreState` (`aks=1 aks-sls=3`)** | **[上游实证]** | 无硬件 SEP 时，`MobileKeyBag` / `securityd` / `backboardd` 强依赖 `AppleKeyStore` 报告设备已解锁状态（Class C/D keybag）。 | 已编入 `AppleKeyStoreState` + `NativeKeyStoreEvents.late.o` + `KeyStoreProbe.o`。若卡在 `waiting for MobileKeyBag` 或锁屏黑屏，检查 `ramoops` 中 `KeyStoreProbe` 是否成功注册用户态事件。 |
| **`watchdogd` 与 Gunyah EL2 Watchdog** | **[上游实证]**<br>(`piano/docs/el1-hyp-notes.md`) | 1. 用户态 `watchdogd` 在非苹果硬件极易误杀重启，已通过 `disable-watchdogd=1` 关闭。<br>2. Gunyah EL2 Hypervisor Watchdog（SMCCC `0x86000005..08`）在 HLOS 启动时默认未开启，Stage-1 已实证可稳定运行无需喂狗；若未来出现 ~30s 规律硬重启，需查 Gunyah WDT SMC `CONTROL(2=disable)`。 | 保持 `disable-watchdogd=1` 与 `-no_slto_panic`。 |
| **iOS 27 `24A446` 用户态 ABI & 19.2→24 MHz 时基** | **[本机实测]** + **[上游实证]** | 1. `nx819j-darwin27-userspace-abi.patch` 已覆盖 `0x100` 字节 `_posix_spawnattr`、`lockdown_mode_state_public` 与 `hw.pagesize`。<br>2. 高通 `CNTFRQ_EL0 = 19.2 MHz`，部分 iOS/macOS 用户态时间换算假定 24 MHz（`piano` 用 `timebase-hz=24000000`，`sheng` 用 `timebase-user=1` 5/4 缩放）。 | 观察 `launchd` 进桌面后动画/定时是否出现 1.25x 偏差或超时；若有，再按 `sheng`/`piano` 方案补 5/4 timebase 缩放。 |

### 闸门 4：`backboardd` / `SpringBoard` 与 `IOMobileFramebufferLegacy` (GOP 软合成显示)
| 检查项 | 证据等级 | 事实与潜在风险 | 实证对策 / 判定标准 |
| :--- | :---: | :--- | :--- |
| **`iPhone17,2` `IOMobileFramebufferLegacy` PAC 虚表差异** | **[本机实测]** | `iPhone17,2 (24A446)` 与 `iPad17,3 (24A446)` 共享全部 379 槽位与全部字段偏移（`size=0x1dd8`），但有 **3 个槽位 PAC diversity 不同**：Slot 214 (`0xd5cf`), **Slot 216 (`supportedFrameInfo`, `0x7dc3`)**, Slot 257 (`0xf329`)。 | [`build_nx819j_legacy_display_27.py`](../unixnu/nx819j/scripts/build_nx819j_legacy_display_27.py) 已按 `iPhone17,2` 实测 diversity 动态求解标识名。**实机特别留意 Slot 216 (`supportedFrameInfo`)**：若 `backboardd` 调用时发生参数或 PAC 异常，立刻在 `ramoops` 中定位调用点。 |
| **QuartzCore 半浮点 (FP16) vs 8-bit BGRA GOP** | **[上游实证]**<br>(`sheng/porting.toml`) | 在 `vmm-present=1` 环境下，QuartzCore 可能倾向提交 FP16 (`RGBA16F`) 表面，而 UEFI GOP (`0xF8C7A000`) 固定为 32-bit `BGRA8888`。`sheng` 通过 `ca-fb-8bit=1` 强制输出 8-bit BGRA。 | 若实机出现 `backboardd` 已跑起来但 GOP 花屏/黑屏或报像素格式不匹配，优先在 `board.toml` `kernel_args` 增加 `ca-fb-8bit=1` 验证。 |
| **屏幕分辨率缩放 (`offline-legacy-unit-scale=3`)** | **[本机实测]** | NX819J 屏为 `1216×2688`（约 3x Retina，接近 iPhone 16 Pro Max `1320×2868 @3x`），当前已设 `offline-legacy-unit-scale=3`、`vsync=120`。 | 首启正常应看到苹果 Logo → 直接跳过 Setup (`data-skip-setup.dbr`) 进入 iOS 27 锁屏/主屏幕（`SBDisableAutoDim` 已预设，不会自动熄屏）。 |
| **无触控/无按键阶段如何确认交互** | **[本机实测]** | Stage-2 尚未接入 `QcomGeniSpi` + Synaptics TCM 触控，因此进桌面后画面可渲染/时钟可走动但不能点按。 | 看到锁屏/主屏幕且 `ramoops` 确认 `SpringBoard` 常驻即宣告 Stage-2 通关，随即切入 Stage-3（ESPI/轮询 SPI19 Synaptics 触控 + GPIO 侧键）。 |

---

## 二、原生 Metal GPU 驱动跨代实证调研（SM8550 → SM8750 → SM8850 → SM8975）

### 2.1 行业/社区实证先例总览（确认“直接走 Metal”的两条成熟路线）

高通平台上运行 iOS / macOS 的原生 Metal GPU 驱动**均不依赖任何用户态转译模拟器，直接以 Apple `Metal` 驱动插件形式接入 QuartzCore / WindowServer / backboardd**。截至 2026-12，社区已跑通**两条实证路线**：

| 路线 | 代表设备与公开仓库 | 架构链路 | 实测成熟度 | 优缺点评估 |
| :--- | :--- | :--- | :--- | :--- |
| **路线 A：Turnip + `metal2vulkan` (`AdrenoMetal`)** | • **SM8850 (Adreno 840, `0x44050a31`)**：[`ShueiTsuki/data-a-live`](https://github.com/ShueiTsuki/data-a-live)（小米 17 Pro iOS 16）、[`yu982110/lafa-gpu-build`](https://github.com/yu982110/lafa-gpu-build)（真我 GT8 Pro）<br>• **SM8750 (Adreno 830, `0x44050001`)**：[`lenzhang/UniXNU-xiaomipad8pro`](https://github.com/lenzhang/UniXNU-xiaomipad8pro)（小米平板 8 Pro，Gunyah EL1 + macOS 27.3） | `Apple Metal API` → `NativeAdrenoMetal` Bundle → `metal2vulkan` (AIR→SPIR-V) → **Mesa Turnip (Vulkan `a8xx`, 固定基线 `85fda3b` + Darwin KMD 补丁)** → `NativeAdrenoABI v1/v2` → XNU 内核 Adreno 驱动 | **★ Gen8 (`a8xx`) 极成熟**：<br>• SM8850 Adreno 840：`590/592` CA 着色器零失败编译，`backboardd` 60fps 合成（3–4ms/帧 @ 726MHz）<br>• SM8750 Adreno 830：macOS 27.3 连续 10 分钟 3D `59.98 fps` 零故障、Chrome WebGPU `6/6` + WebGL 2、Core Image 4032px `30/30` 全过，4K 分页显存上限 7 GiB | **优点**：直接白嫖 Mesa `Turnip` 对 **`a8xx` / `gen8`** 全部寄存器、GMEM、UBWC、IR3 编码器的现成支持，开荒新代际最快！<br>**缺点**：多一层 SPIR-V / Vulkan 抽象，内存占用和首启编译耗时略高于路线 B；缺少光栅顺序组 (`inplace_copy_lpf/h`，CA 会自动规避)。 |
| **路线 B：纯原生 `NativeMetal v2`（零 Vulkan/Turnip/LLVM）** | • **SM8550 (Adreno 740, `0x43050a01`)**：[`UniXNU/NativeMetal`](https://github.com/UniXNU/NativeMetal)（`nm01–nm04a` 实机 `3048×2032 @ 120 Hz` 稳 `119+ fps`）<br>• **SM8650 (Adreno 750)**：[`breezeczz/UniXNU-caihong`](https://github.com/breezeczz/UniXNU-caihong) | `Apple Metal API` → `NativeAdrenoMetalV2.bundle` (ObjC++) → `air-to-nir` → 静态链接 Mesa `libnir.a` + `libfreedreno_ir3.a` → Rust `metal-plan` → `pm4-a7xx` → `NativeAdrenoABI v2` → XNU 内核 Adreno 驱动 | **★ A7xx 极成熟，A8xx 尚未有现成 `pm4-a8xx` 后端** | **优点**：零 Vulkan/Turnip 运行时开销、Wired/BO 内存占用显著更低、120 Hz 帧时间极稳、满足 `gpu-bundle-system=1` 严格沙盒。<br>**缺点**：需自行维护 `pm4-a850` 命令流生成器（比直接复用 Mesa Turnip `a8xx` 工作量大一个数量级）。 |

### 2.2 SM8750 (`Adreno 830`) & SM8850 (`Adreno 840`) 已踩完并证实的 Gen8 (`a8xx`) 关键坑点

以下全部来自 `ShueiTsuki/data-a-live` (`GPU_PLAN.md`) 与 `lenzhang/UniXNU-xiaomipad8pro` (`docs/drivers/gpu.md`, `gpu-userspace.md`) 的实机血泪总结，SM8975 开路时**直接跳过这些弯路**：

1. **内核 Ringbuffer 从 A740 迁到 Gen8 (`a8xx`) 的寄存器重映射**（**[上游实证]** `data-a-live`）：
   - BR/BV 包装格式沿用 Linux `a8xx`，但核心控制寄存器变更：
     - 写栅栏（Fence）：`0x885 → 0x82c`
     - CP 计时器：`0x980 → 0x8e7`
     - GMU 计时器：`0x1f888 → 0x1f840`（并按新 GMU 基址重算）
     - 新增 BV 读指针寄存器：`0x808`
     - 非上下文寄存器、UCHE、UBWC 与 slice 拓扑直接对齐 Linux `drivers/gpu/drm/msm/adreno/a8xx_gpu.c` 的 `a8xx_hw_init`。
2. **Turnip 分段提交导致 BR/BV 互锁卡死**（**[上游实证]** `data-a-live` patch `0194`）：
   - Turnip 默认把大提交拆成 16 段一组，在 Gen8 BR/BV 双流并发下会相互等待死锁；将单次提交容量扩至 **128 段**后彻底根治。
3. **每次提交全量刷导入图像 Cache 导致帧时间暴涨**（**[上游实证]** `data-a-live` patch `0195`）：
   - 去掉冗余全量缓存刷新后，单帧合成耗时从 `27 ms` 降至 `10–15 ms`；拉升 GPU 频率至 `726 MHz` 后降至 **`3–4 ms`（稳跑 60 fps）**。
4. **CoreAnimation 181 个“帧缓冲读取”着色器翻译失败**（**[上游实证]** `data-a-live`）：
   - 根因是早期设备能力描述未声明 `VK_EXT_rasterization_order_attachment_access`；Turnip 对所有 Adreno 均原生声明该扩展，开启后 `QuartzCore` `590/592` 条管线零失败编成 Adreno 840 机器码。
5. **沙盒挂载与大显存架构**（**[上游实证]** `piano` + `sheng`）：
   - 系统路径挂载 GPU Bundle（`gpu-bundle-system=1` 或只读 App cryptex bindfs）可实现**零 Seatbelt 放宽**；
   - 相比固定 1 GiB 显存池，`piano` 证实 **4 KiB 分页 GPU 内存 + 每客户端 4 GiB 虚拟窗口** 可在 Gunyah EL1 下零缺页稳定支撑 Core Image / 4032px 图片 / WebGPU。

---

### 2.3 SM8975 (`Hawi` / `NX819J`) 实测 GPU 硬件基线（提取自本机 `images/vendor_boot_a.img`）

所有参数均为 **[本机实测]**（解析自原厂 `vendor_boot_a.img` DTB #0/#1），可直接作为未来 SM8975 GPU 驱动（内核 + Mesa）的硬依据：

| 硬件维度 | SM8850 (`Adreno 840`) 对照 | **SM8975 (`NX819J` 实测)** | 架构差异与复用判断 |
| :--- | :--- | :--- | :--- |
| **GPU 型号 / 兼容串** | `Adreno 840` (`gen8`) | **`Adreno850v2`**<br>`qcom,adreno-gpu-gen8-11-1`（v1 为 `gen8-11-0`） | **同属 `a8xx` / `0x4405` Gen8 家族**，不是全新架构断代！ |
| **`qcom,chipid`** | `0x44050a31` | **`0x44051401`**（v1 `0x44051400`；上游补丁另有 `0x44051431` 变体） | 仅需在 Mesa `fd_dev_info` / Turnip 与内核表注册 `0x44051401`（注意上游报道 A850 的 cat4/SFU repeat 编码微调） |
| **Slice / GMEM / UBWC** | 3-slice, `18 MiB` GMEM | **3-slice**（实测 `gpu-0-0..gpu-2-2` 9 温区）、**`qcom,ubwc-mode = 6` (UBWC 6.0)**、`min-access-length = 0x20` (32B) | 与 A840 同为 3-slice；UBWC 6.0 与 MAL 32B 需和 Linux 7.4+ `drm/msm` `a8xx` 对齐 |
| **KGSL / RSCC / GPUCC** | `0x03d00000` 系 | `kgsl`: `0x03d00000` (`0x40000`)<br>`rscc`: `0x03d50000` (`0x10000`)<br>`cx_dbgc`: `0x03d61000` (`0x3000`)<br>`gpucc`: `0x03d90000` (`0x10000`)<br>`cx_misc`: `0x03d9e000` (`0x2000`) | 地址布局与 SM8750/SM8850 Gen8 高度一致 |
| **GMU (`qcom,gen8-gmu`)** | `qcom,gen8-gmu` | `gmu`: **`0x03d37000` (`0x68000`)**<br>`gmu_ao_blk_dec2`: **`0x03d40000` (`0x10000`)**<br>`power-domains`: `cx`, `gmu_cx`, `gmu_mx`, `gx` | 标准 Gen8 GMU；固件文件（`gen81100_gmu.bin` / `zap.mbn`）需从 `super.img` 的 `vendor/firmware` 提取（已确认不在 `modem_a.img`） |
| **GPU SMMU** | `qsmmu-v500` | **`0x03da0000` (`0x40000`)** (`qcom,qsmmu-v500`, `qcom,adreno-smmu`)<br>SID：`gfx3d_user=0`, `gfx3d_lpac=1`, `gfx3d_secure=2`, `gmu=5` | 可直接复用 `UniXNU/ArmSmmu4K` |
| **硬件中断** | SPI | **全部为 GICv3.1 `ESPI`**：<br>`kgsl_3d0_irq = ESPI 364 (0x16c)`<br>`cx_host_irq = ESPI 144 (0x90)`<br>`gmu hfi = ESPI 368 (0x170)`<br>`gmu = ESPI 369 (0x171)` | **硬前置依赖**：在开 GPU 前**必须先给 `ArmCpu` 补齐 GICv3.1 ESPI 支持**（同时造福 UFS `ESPI 329`、触控 `ESPI 920`、UART7 `ESPI 899`） |

### 2.4 红魔 SM8975 GPU 实证决策建议（分步开路，绝不硬刚）

1. **不要跳步**：严格遵循 **`Stage-2 (GOP 进 SpringBoard)` → `Stage-3 (ArmCpu GICv3.1 ESPI + 触控 + 按键 + UFS 中断)` → `Stage-4 (Adreno 850v2 GPU)`**。因为 SM8975 的 GPU/GMU 全部 4 路中断都是 ESPI，先打通 `ArmCpu` ESPI 是共同前置条件。
2. **Stage-4 GPU 选型决策（先路线 A 后路线 B）**：
   - **Stage-4A（最快点亮硬合成桌面）**：**先走路线 A（`NativeAdrenoABI v2` + `AdrenoMetal` + `metal2vulkan` + Mesa `Turnip a8xx`）**。
     - 实证理由：SM8750 (`piano`) 和 SM8850 (`data-a-live`) 已在同代 Gen8 (`0x4405xxxx`) 上跑穿全部路径，且可在 **Linux 宿主上先用 Mesa `drm-shim`（冒充 `0x44051401`）+ `spirv-val` 离线跑通全部 iOS 27 `QuartzCore` 着色器编译验证**，零风险验证编译器与 IR3 编码，无需盲测真机。
     - 硬件验证按 `data-a-live` 实证分级：先在 `images/super.img` 提取 `gen81100` GMU/ZAP 签名固件，按 S1–S15（上电 → GMU HFI → ZAP → SMMU → CP Ring → 简单 Clear/Triangle）逐级打通。
   - **Stage-4B（极致性能与 120 Hz 低内存）**：待 Stage-4A 跑稳且内核 `NativeAdrenoABI v2` 成熟后，再将 `UniXNU/NativeMetal` 的 `pm4-a740` 后端扩展为 `pm4-a850`，切换至零 Vulkan/Turnip 的纯原生 `NativeAdrenoMetalV2.bundle`。
