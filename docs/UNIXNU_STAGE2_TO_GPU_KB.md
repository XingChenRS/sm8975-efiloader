# UniXNU Stage-2 (`launchd` / `SpringBoard`) 与 SM8975 (`Adreno 850v2`) GPU 实证知识库 (`UNIXNU_STAGE2_TO_GPU_KB.md`)

> **最后更新**：2026-12-07（分支 `multiboot-dev`，**R23 点亮 `GX ON`、R24 一次全绿通关 Stage-4A-5 `CP_ME_INIT + ZAP + DMA Fence`**，并完成 **R25 Stage-4B `Adreno830` / `iPhone17,2` `IOAcceleratorES` / `AdrenoMetal` 精确适配审计**）  
> **方法论**：严格区分 **[本机实测]**（NX819J 真机日志或本地原厂镜像提取）、**[上游实证]**（`UniXNU/UniXNU-sheng`、`Shad0w23333/Adreno830`、`IssacL04/UniXNU-Pagani-Drivers`、`lenzhang/UniXNU-xiaomipad8pro`、`ShueiTsuki/data-a-live`、主线 Linux 7.4+）、**[推断/待实机验证]**。**凡遇简单判断无法解决的卡点，立即停止硬撞，先调研社区与原厂证据再出手，并实时更新本库与清理过时内容。**

---

## 一、Stage-2 启动链（挂载根卷 → `launchd` → `backboardd` → `SpringBoard`）故障树与避坑清单

基于 Stage-1 零 Panic 通关基线（[`dumps/unixnu_run3_ramoops.txt`](../dumps/unixnu_run3_ramoops.txt)，已跑穿 `corecrypto` → `IONVRAM` → `AppleImage4` → `AMFI` → `Sandbox` → `BSD/apfs` → 8 核 PSCI），进入 Stage-2 后依次经过 5 个关键闸门：

### 闸门 1：`ShengUfs` 接管 SM8975 UFSHCI 5.0 与 `apps-smmu` — **[本机实测·已通关 R7]**
| 检查项 | 证据等级 | 事实与潜在风险 | 实证对策 / 判定标准 |
| :--- | :---: | :--- | :--- |
| **控制器模式（SDB vs MCQ）** | **[本机实测·已通关]** | R4 实机寄存器转储证实 SM8975 `ufshc@1d84000` 为 `cap=0xd5c7071f`, `ver=0x00000500` (UFSHCI 5.0), `hwver=0x70010000`, **`cfg300=0` (UEFI 留在 Legacy SDB)**，非 MCQ！ | 无需改写 MCQ，纯 Legacy SDB 轮询全速工作。 |
| **`apps-smmu` 接管 (`0x02e00000`, `SID=0x60`)** | **[本机实测·已通关]** | R4 实测 `IDR1=0x60000051` (81 banks), `IDR2=0x00005211` (36-bit IAS/OAS)，UEFI 已配置 Gunyah 授权的 **Bank 2 VA64 bypass** (`SMR[2]=0x80000060`, `S2CR[2]=0x00000002`, `CBAR[2]=0x0001f030`, `CBA2R[2]=1`, `SCTLR[2]=0x0a9f00e0`)。改写到 Bank 80 会失败。 | 必须设 `preserveExisting=true` 原样保留 Bank 2，并执行 `syncUfsSmmu` (`TLBIALLNSNH @ 0x68 = 0xffffffffU` + `sTLBGSYNC @ 0x70 = 0xffffffffU`)。 |
| **M-PHY Hibern8 唤醒与 `UTRIACR`** | **[本机实测·已通关]** | R3–R5 连续 `NOP OUT` 超时 (`db=1, IS=0, OCS=0x0f`) 的唯一元凶是 M-PHY 在 UEFI 移交后处于 Hibern8 (`MPHY_TX_FSM_STATE (0x00410000) == 1`)，且 `0x17` 是 ENTER、**`0x18` 才是 `DME_HIBERNATE_EXIT`**！ | 发 `DME_GET(0x00410000)`，若 `tx==1` 则发 **`0x18` (`DME_HIBERNATE_EXIT`)** 等 `IS.UHXS (0x20)`，清 `UTRIACR (0x4c) = 0` 并在 `hostWaitRegister` 加 `yield`。R7 实机 `tx=1->5` 一次通关！ |
| **GICv3.1 `ESPI 329` 与纯轮询性能** | **[本机实测·已通关]** | 纯轮询在 R7–R10b 中稳定高速读取 3.3 GB dyld 缓存并挂起 3 个 APFS 卷，启动全流程 <15s。 | Stage-3 再为 `ArmCpu` 补齐 GICv3.1 ESPI（`INTID = 4096 + N`）解锁 UFS/触控/GPU/UART 中断。 |

### 闸门 2：`SourceStorage` + `VerifiedRoot` + 42 GiB `Data` APFS + `SystemOS` — **[本机实测·已通关 R8]**
| 检查项 | 证据等级 | 事实与潜在风险 | 实证对策 / 判定标准 |
| :--- | :---: | :--- | :--- |
| **`SHNGROOT v2` + APFS 3 卷挂载** | **[本机实测·已通关]** | R7 补齐 6 个 `_vnop_*_desc` 后，R8 实机一次性挂起 **`disk5s1 (Rave24A446.D94OS)`** + **`disk3s1 (SystemCryptex)`** + **`disk1s1 (42 GiB Data)`** 全部 3 卷！ | `kernel.macho.vroot` SHA-256 前 16 位恒为 `8b5432a26f1ee4aa`，与真机 `ios_userdata` 永久匹配。 |
| **42 GiB `Data` 卷首次初始化 (`data-reset=1`)** | **[本机实测·已通关]** | 首次启用 `data-persist=2` 必须执行一次带 `data-reset=1` 的引导将 42 GiB 种子写入 `ios_userdata`（否则 `disk1` 写入返回 `EBUSY (16)`）。 | R8 已通过 0.8s 热推 `unixnu.toml` 完成首次落盘（`watchdogd launch policy: 0`）；此后所有启动保持干净配置（无 `data-reset=1`）持久化复用。 |
| **`vmwait` 死锁与 4K dyld 缓存映射** | **[本机实测·已通关]** | 合入 `vmwait-dyld-pager-source-release.patch` 后，`launchd` 及 105+ 用户态进程 100% 顺利映射 system-wide dyld shared cache，无任何 pager 死锁。 | 保持该补丁与 47-bit `T0SZ_USER` + 16-bit ASID 补丁栈不变。 |

### 闸门 3：`launchd` → `AMFI` / `Sandbox` / `AppleKeyStore` — **[本机实测·已通关 R9b–R10]**
| 检查项 | 证据等级 | 事实与潜在风险 | 实证对策 / 判定标准 |
| :--- | :---: | :--- | :--- |
| **`Sandbox` / `APFS` `_thread_tid` 缺口** | **[本机实测·已通关]** | R8 首次进入 `/sbin/launchd` 即被 `Sandbox` GOT `0x83c23c0` 未映射拦截；全镜像 253 kext 审计确认它与 `APFS` (`0x83d63f8`) 等 5 个 kext 均指向 `_thread_tid`。 | `port_24a446_iphone17.py` `augment_iphone_got_anchors()` 自动交叉核验并注入 `_thread_tid`，R9b 跑通 20+ 早期任务及 `FIPSPOST_USER` 24/24 (166 ms) 与 `launchd_cache_loader`！ |
| **AMFI `OSEntitlements.cpp:863` 错误 `14`** | **[本机实测·已通关]** | 仅导 `unixnu_kernel_stack_shift = 15` 而不改 `osfmk/kern/stack.c` 栈对齐仍会触发 DER 迭代器 `sp & 0x7fff < 0x80` 误杀。 | `nx819j-kernel-stack-alignment.patch` 改为 `roundup_pow2(kernel_stack_size + ptoa(3)) - 1` (32 KiB 含护卫页对齐) + `nx819j-oryon-19m2-rtclock.patch`；R10 实机达成 `Early boot complete` 并拉起 **105+ 系统守护进程**！ |

### 闸门 4：`backboardd` / `SpringBoard` 与 `IOMobileFramebufferLegacy` (GOP) — **[本机实测·R10b 零 Panic 存活 60s+]**
| 检查项 | 证据等级 | 事实与潜在风险 | 实证对策 / 判定标准 |
| :--- | :---: | :--- | :--- |
| **`NativeLegacyDisplay` `v_display==0` 阻塞发布** | **[本机实测·已通关]** | Stage-1 文本终端设 `PE_state.video.v_display = 0`，导致 `NativeLegacyDisplay` 卡在 `stage 8`。 | `prepare_stage2_macos.py` 放行 `video.v_display == 1 || video.v_display == 0` + `ca-fb-8bit=1`，R9b/R10 发布成功 (`1216x2688 stride 4864`)。 |
| **`iPhone17,2` `IOMobileFramebufferLegacy` 4 个纯虚槽 PAC diversity 陷阱** | **[本机实测·已通关 R10b]** | **本知识库事先预警的 Slot 216 (`supportedFrameInfo`) 在 R10 精确命中！** `IOMobileFramebufferUserClient` 通过 `IOMobileFramebuffer*` 调用 `slot 216 (+0x6c0)` 时校验基类 PAC diversity **`0xbd70`**，而 `IOMobileFramebufferLegacy` 虚表中的 4 个 `__cxa_pure_virtual` 槽（`214/216/257/258`）原厂填了占位 diversity (`0xd5cf/0x7dc3/0xf329/0xcd03`)。 | R10b 本地 4 秒热修 `__ZTV19NativeLegacyDisplay` 这 4 槽为基类 diversity (`0xb486/0xbd70/0x358b/0xe1af`) 后越过 `IOMobileFramebufferUserClient::s_map_display_type` 且 **60s+ 零 Panic 存活**；已永久固化进 [`build_nx819j_legacy_display_27.py`](../unixnu/nx819j/scripts/build_nx819j_legacy_display_27.py)！ |
| **屏幕分辨率与交互接力** | **[本机实测]** | `1216×2688` (`offline-legacy-unit-scale=3`, `ca-fb-8bit=1`, `vsync=120`)；下一步确认屏幕显示状态并切入 Stage-3（GICv3.1 ESPI + SPI19 Synaptics TCM 触控 + GPIO 侧键）。 | 社区新增 SM8750 Oryon 参考：`5aaee9/tb322fc-unixnu-macos`（`DramStage1.h` 36-bit Stage-1 SMMU + 14.8 GiB `adt-memory-banks` + Adreno 830 120Hz）、`yzddmr6/onepluspad-2pro-macos`（★234）、`limingerf/UniXNU-tb710fu`。 |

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
| **GMU (`qcom,gen8-gmu`)** | `qcom,gen8-gmu` | `gmu`: **`0x03d37000` (`0x68000`)**<br>`gmu_ao_blk_dec2`: **`0x03d40000` (`0x10000`)**<br>`gxclkctl`: **`0x03d64000` (`0x6000`, `GX_GDSCR=0x4024`)**<br>`zap`: **`0x9959c000` (`0x4000`)**；实测 **`speedbin=0x150`**；**`GMU_GENERAL_10` 必须写 `0x080b0100`**（`ADRENO_GMU_REV(8,11,1)` → `gen81100_gmu.bin` `0x9b84` 命中 `tbl 0x1d874`, `pll_type=7` = Hawi Taycan EHA-T `0xa5c400e7/0a806160/f51dea20`）<br>**SM8975 专属三轨电源域与时钟（R16-A 全绿）**：RPMh 投 `gmxc.lvl (0x300d0)` + `mx.lvl (0x30010)` + `cx.lvl (0x30000)` → `CX_GDSC (0x9080)` + `MXG_GDSC (0x961c)` + `GPU_CC_PLL0 (788MHz)` + `CX_GMU_CLK (08002001)`<br>**R18–R24 全栈实测通关**：<br>• R18：CB2 PTE `0x0f03` 加载 `gen81100_gmu.bin` (`ver=50060020/50000039/20070001`) → GMU CM3 4.7ms 冷启动 `fw_ok=1 hfi_ok=1`；<br>• R23 (`dumps/unixnu_r23a_gpu4_ramoops.txt`)：HFI `M1..M9` 全 `ACK=0` + **`oob=1` + `gx_on=1` + `gx_gdsc=80223800` + `gxpll=e0000005` + `rbbm=00000001/00000018`**；<br>• R24 (`dumps/unixnu_r24a_gpu5_ramoops.txt`)：SMMU CB0 (`SID 0+1`) + `CP_SMMU_APERTURE(0)=0` + `SQE/AQE` + `CP_ME_INIT (rp=10/10 bv=10)` + **`ZAP PAS 13 (0/0)` + `CP_SET_SECURE_MODE 0`** + **`CP_MEM_WRITE/CP_EVENT_WRITE7` 实机 DMA 写回 `12345678/feedface`**（零故障）！<br>**实测 `cmd-db` 与 `vendor_boot` DTB[0] 表**：`gfx.lvl=30050`, `gmxc.lvl=300d0`, `cx.lvl=30000`, `mx.lvl=30010`；`SH0=50004(u=10600000,w=128,v=1)`, `MC0=50000(u=5300000,w=16,v=0)`, `ACV=5007c(u=1,w=0,v=13)`, `CN0=50038(u=140000,w=4,v=5)`；`pwrlevels-0` 20 档 (`125..1025 MHz`)；`qcom,gmu-freq-table`: `556/788/825/880/917 MHz`；`qcom,bus-table-ddr`: 12 档 (`0..20832031 kBps`) | **Stage-4A 100% 通关**；直接按 §2.5 进入 Stage-4B |
| **GPU SMMU** | `qsmmu-v500` | **`0x03da0000` (`0x40000`)**，**R14-A 实测 `scr0=00200406 idr0=4d017e18 idr1=40000015 idr2=00005511 smrg=24 cb=21 active_smr=0000`** (`global_pages=32`, CB2=`0x22000`)<br>SID：`gfx3d_user=0`, `gfx3d_lpac=1`, `gfx3d_secure=2`, `gmu=5` | 空闲零冲突，直接建 CB2 (`SID 5`) 4K AArch64 页表 |
| **硬件中断** | SPI | **全部为 GICv3.1 `ESPI`**：`kgsl=4460`, `cx_host=4240`, **`hfi=4464`, `gmu=4465`**；**R14-A 实测 `armcpu_spi_attach(4464/4465)` 均 `rc=0 rb=a003` 通关！** | GICv3.1 ESPI 已实机验通 |

### 2.4 红魔 SM8975 GPU 实证决策建议（分步开路，绝不硬刚）

1. **不要跳步**：严格遵循 **`Stage-2 (GOP 进 SpringBoard)` → `Stage-3 (ArmCpu GICv3.1 ESPI + 触控 + 按键 + UFS 中断)` → `Stage-4 (Adreno 850v2 GPU)`**。因为 SM8975 的 GPU/GMU 全部 4 路中断都是 ESPI，先打通 `ArmCpu` ESPI 是共同前置条件。
2. **Stage-4 GPU 选型决策（先路线 A 后路线 B）**：
   - **Stage-4A（最快点亮硬合成桌面）**：**先走路线 A（`NativeAdrenoABI v2` + `AdrenoMetal` + `metal2vulkan` + Mesa `Turnip a8xx`）**。
     - 实证理由：SM8750 (`piano`) 和 SM8850 (`data-a-live`) 已在同代 Gen8 (`0x4405xxxx`) 上跑穿全部路径，且可在 **Linux 宿主上先用 Mesa `drm-shim`（冒充 `0x44051401`）+ `spirv-val` 离线跑通全部 iOS 27 `QuartzCore` 着色器编译验证**，零风险验证编译器与 IR3 编码，无需盲测真机。
     - 硬件验证按 `data-a-live` 实证分级：先在 `images/super.img` 提取 `gen81100` GMU/ZAP 签名固件，按 S1–S15（上电 → GMU HFI → ZAP → SMMU → CP Ring → 简单 Clear/Triangle）逐级打通。
   - **Stage-4B（极致性能与 120 Hz 低内存）**：待 Stage-4A 跑稳且内核 `NativeAdrenoABI v2` 成熟后，再将 `UniXNU/NativeMetal` 的 `pm4-a740` 后端扩展为 `pm4-a850`，切换至零 Vulkan/Turnip 的纯原生 `NativeAdrenoMetalV2.bundle`。

### 2.5 Stage-4B 实证接力清单（R25 `Adreno830` + `AGXAccelerator` + R26 `AdrenoMetal`，已完成逐行审计）

1. **`iPhone17,2` (`24A446`) `IOAcceleratorES` 精确 ABI**（**[本机实测]** 提取自 R24 `kernel.macho`，`collection_slide=0x1f000000000`，可直接写入 `ioaccelerator-base-abi-24A446-iphone17.json`）：
   - `metaclass` (`IOAcceleratorES::gMetaClass`): **`0xfffffe000b952818`**（滑后 `0xfffffff00b952818`）
   - `protected_compatible_constructor_aliases` (`C2`): **`0xfffffe000a04e610`**（别名 `0xfffffe000a04e648`，写入签名 vtable `0xfffffff0082984a0`）
   - `nondeleting_destructor` (`D2`): **`0xfffffe000a04e680`**（尾调 `IOService::D2`）
   - `get_meta_class`: **`0xfffffe000a04e6f0`**；`instance_bytes = 136 (0x88)`；`virtual_entries = 168`；`operational_overrides = []`（纯 `IOService` 零覆写子类）。
2. **`Shad0w23333/Adreno830` 嫁接至 SM8975 的 6 处精确差异**（**[上游实证]** 逐行审计确认）：
   - **GICv3.1 ESPI 放行**：`Adreno830Start.cpp:922,1241` 原仅校验 `32 <= intid < 1020`，必须同时放行 `4096 <= intid < 5120`（我方 `ArmCpu.cpp` 已具备完整 ESPI 支持；且默认 `annibale` 档位不依赖 GPU/GMU/SMMU IRQ，可先轮询通关 S0–S10 再开 `irq=1`）。
   - **GMU Chip ID**：`Adreno830Start.cpp:1517` `bindGmu()` 默认用 SM8750 `A830_GMU_CHIPID`，必须改为 **`0x080b0100u`** (`gen8-11-1`)。
   - **SM8975 电源/时钟**：`platform/sm8750/Sm8750GpuPower.c`（+ `Sm8750Rpmh.c` `Sm8750RpmhHostRails` 补 `gmxc.lvl`）替换为已实机验通的 SM8975 Hawi 上电序列（`CX_GDSC 0x9080` + `MXG_GDSC 0x961c` + `PLL0 788MHz` + `GmuRcg=0x100` + `HubRcg 0x93f0=0x505` + `GCC 0x7101c/0x7d000`）。
   - **频率表绕过 SM8750 硬编码**：`A830Votes.cpp:19,348` 在 `annibale && maxlevel==0` 时强制校验 SM8750 的 `{160, 222, 342}` MHz 三档；将 `knobs.maxlevel` 设为 `16`（启用 `A830VotesFullTable`）即可直接使用 SM8975 `pwrlevels-0`（`A830Votes::gxSecondary` 已自动优先选 `gmxc.lvl`）。
   - **UBWC 6.0**：`A830Cp.cpp:232` `switch(config.ubwc_mode)` 目前只写到 `case 5`，需核对主线 Linux `a8xx_gpu.c` 为 SM8975 **`ubwc_mode = 6`** 补 `case 6:`。
   - **SMEM `soc_id`、QFPROM speedbin 与固件槽**：核对 SM8975 `d->soc.id` 与 QFPROM `0x140 >> 19 & 0x1ff`（`bit_offset=19`，原代码硬编码传 `0`），并将 `Adreno830Board` 4 份固件指向 `gNx819jGpuFwSlot` 保持零闭源固件入库。
3. **`xnu-12377` 必合 GPU 补丁（均已在 `UniXNU/UniXNU` `patches/xnu-12377/` 现成存在）**：
   - `zzx-pmap-sync-64bit-pa.patch`：**SM8975 36-bit DRAM (`0x8C0000000`) 必打！** 修复 `pmap_sync_page_attributes_phys` 中 `(pp << PAGE_SHIFT)` 32 位移位丢高位导致 BO/IOSurface 刷缓存触发 `phystokv` 拒绝。
   - `zzw-native-adreno-sandbox-grant.patch`（+ `zzwb-native-sandbox-grant-set-properties.patch`）：放行 `NativeSandboxGrantProcess` 名单访问 `AGXAccelerator`。
   - `zzy-native-gpu-addon-mount.patch`：支持 `gpu-addon=1` 挂载 `NativeAdrenoMetal.bundle`（注意核查第 308 行 lower 可见校验路径 `/System/Library/Extensions/AGXMetalA10.bundle` 在 `iPhone17,2` 是否需改为 `AGXMetalG17P.bundle` 或存在目录）。
4. **用户态 `AdrenoMetal` (`ios27` arm64e) 流水线**：
   - 固定 Mesa 基线：`85fda3b36405bcaea8bffc64aa4f2651dc90770d`（需确认/在 `src/freedreno/common/freedreno_devices.py` 增补 `0x44051401` `Adreno 850v2` 条目）；
   - 构建命令：`build-turnip-darwin.py --target ios27` → `build-adreno-metal-plugin.py --target ios27` → `ADRENO_PLUGIN_DIR=build/adreno-metal-plugin27 make-gpu-addon.py --publish --no-daemon build/gpuaddon.bin`；
   - 将 `trust.json` 中的 `NativeAdrenoMetal` + `libvulkan_freedreno.dylib` CDHash 合入 `owner-trust.bundle`，通过 `./unixnu build payload --gpu-addon` 打包并启用 `gpu-addon=1`。

---

## 三、同家族平台（SM8750 / SM8850 / SM8975）Stage-3/4 高频故障与实证修法速查表

汇总自 `lenzhang/UniXNU-xiaomipad8pro`（SM8750 Gunyah EL1）、`5aaee9/tb322fc-unixnu-macos`（SM8750P Oryon）、`yzddmr6/onepluspad-2pro-macos`（SM8750 完整日常版）、`IssacL04/UniXNU-Pagani-Drivers`（Synaptics S3910 TCM SPI）与 `ShueiTsuki/data-a-live`（SM8850），用于本机 Stage-3/4 复现异常时**直接对号入座**：

| 故障域 | 典型症状 / 报错 | 社区实证根因 | 标准修法（本机直接复用） |
| :--- | :--- | :--- | :--- |
| **SPMI PMIC 并发竞态** | 按键/ADC/充电/Wi-Fi 偶尔读出 `status 0x9 (done+dropped)` 或**返回 OK 但寄存器值错乱** (`TYPE=0x00/0x04`) | 多个 kext 各自直接敲 `spmi@c400000` (EE 0) 无串行锁 (`xiaomipad8pro/docs/spmi-lock.md`) | 所有 PMIC 访问必须经由**唯一共享串行锁 (`SpmiArbiter`)**，严禁多驱动并发读写 SPMI |
| **RPMh DRV2 TCS 踩槽** | 触控上电 (`L4B`/`L14B`) 或外设供电偶尔超时/无响应 | `apps_rsc@0x18920000` DRV2 TCS 槽被触控/显示/Wi-Fi/GPU 共用 (`PaganiInput/Drv2Lock.h`) | 全局自旋/互斥锁保护 DRV2 TCS 写入与完成等待；查 `cmd-db@0x81c60000` 获取准确地址 |
| **Synaptics TCM 触控无响应或手势失效** | SPI 读回全 `0x00`/`0xFF`、有坐标但划不开锁屏/多指手势失效 | 1. 未关 HBP raw 模式改选控制器端 LBP 模式，或读取时 TX 未发 `0xFF`；<br>2. TouchComm v2 重试丢了 sequence bit 或未验 CRC6/CRC16；<br>3. HID 报告漏设 **`Touch Valid (0x47) = 1`** 导致 `IOHIDEventDriver` 判为手掌误触！ | 1. 直接复用 `PaganiInput/S3910.c` + `QcomGeniSpi`；<br>2. HID 描述符每个触点强制带 `Touch Valid (0x47)=1`，坐标归一化 `0..32767`；<br>3. 运行时接管 `com.apple.iokit.IOHIDFamily` `IOHIDDevice`（`gMetaClass=0xfffffff00b954580`, 207 槽, 实例 `0xd0`）实现零链接符号接入 |
| **电池与 Type-C 共用 GLINK 通道** | 开真实电池后 USB-C 角色切换或充电状态丢失 | `PMIC_RTR_ADSP_APPS` 通道同时承载 `owner=0x800a` (`qcom_battmgr`)、`0x800b` (UCSI)、`0x800c` (PAN 通知) (`tb322fc/Tb322fcBattery.cpp`) | 在同一驱动内持有通道并按 `owner` 字段解复用；Stage-3A 先发 `AppleSmartBattery (IOPMPowerSource)` 稳定状态栏，Stage-3B 接入 ADSP PAS + GLINK |
| **GOP 软合成极慢 (~3 fps)** | `sheng-fb: copy 13 MB in 356 ms` | `splash_region` (`0xF8C60000..0xFB760000`) 在 `gDramBase` 之外，`wimg_to_pte` 把 `VM_WIMG_WCOMB` 降级为 `Device-nGnRE` | 在 `pmap.c` 强制 `splash_region` 走 `CACHE_ATTRINDX_WRITECOMB \| SH_OUTER_MEMORY`（已合入 `nx819j-scanout-writecombine.patch`） |
| **4K 内核大内存扩容崩 KVA / `__DATA_CONST`** | 扩容至 6–12 GiB 后 `kmem_range_init` 下溢，或 `BOOTSTRAP_TABLE_SIZE=48` 撑爆 `__DATA_CONST` | 1. 4K 内核总 KVA 仅 48 GiB，默认 `ZONE_MAP_VA_SIZE=24G`；<br>2. `bootstrap_pagetables` 在 `__DATA_CONST` 内，48 页增重 128 KiB 撞 `first_kext_const`；<br>3. arm64 XNU `pa_valid` 仅支持单段连续窗 (`docs/extra-ram.md`) | 1. `ZONE_MAP_VA_SIZE` 降至 `16G`（释放 +8 GiB KVA）；<br>2. `BOOTSTRAP_TABLE_SIZE` 精确取 `18` 页（覆盖 6–10 GiB 且留 22 KiB 裕量）；<br>3. 早期调试 KVA 迁至 `L1[56/57]`；未来 >7.5 GiB 可把低地址 `0x80000000` 碎片用作驱动私有 DMA/视频池 |
| **轮询驱动导致高热与待机耗电** | 8 核永远无法进 WFI，机身发烫掉电 | 固定 1ms/10ms 轮询阻塞空闲路径 (`docs/power-irq.md`) + BCM2837 WFI set/way L1D 刷缓存风暴 (`tb322fc/0003`) | 1. 未切 ESPI 前统一采用**自适应轮询**（活动 8–10ms，静默 1s 后降为 40–50ms）；<br>2. 后续补齐 `ArmCpu` GICv3.1 ESPI + Oryon WFI 跳过 set/way 刷缓存 |
| **高通受保护内存误触即硬重启** | 访问某段物理地址瞬间黑屏硬复位 | Gunyah / TZ carve-out (`gunyah_hyp`/`smem`/`tfa`/`qtee`/`splash`) 不可被 XNU 映射为 Normal Cacheable (`SWEET_LESSONS.md`) | 严格把 XNU 窗口限定在 `0x8C0000000` 干净高地址常规内存内，`reserved-memory` 全标 `no-map` |
