# SM8975 (`NX819J`) UniXNU (Format-2) 静态预研与复用蓝图 (`UNIXNU_PORTING_PREP.md`)

> **最新实机进度与故障台账**：本文档为前期架构对照蓝图，当前 `ios-27.0.1-24A446` (`arm64e`) 实机进度（已进 XNU Kext 初始化后期）与补丁细节请查阅 **[docs/BRINGUP_STATUS.md](BRINGUP_STATUS.md)**。
>
> **核心策略：绝不重复造轮子**。充分复用 [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) Format-2 现有组件，吸收同代高通 Oryon 社区移植（小米 17 SM8850 [UniXNU-pudding](https://github.com/daisukiKaffuChino/UniXNU-pudding) 与一加 13 SM8750 [UniXNU-dodge](https://github.com/Biaogo/UniXNU-dodge)）的实测经验，并直接发挥本仓库 `BootMenu.efi` + 原厂 SM8975 UEFI 的独特红利。

---

## 1. 本机相比常规手机移植的“降维打击”优势

标准 UniXNU 6 层启动链在普通手机上最耗时的前两层（BootShim + 重写 Mu-Silicium UEFI），在本机**完全不需要重造轮子**：

| UniXNU 标准层级 | 普通手机（如 SM8850 `pudding`） | 红魔 SM8975 (`NX819J`) 现有底座 |
| :--- | :--- | :--- |
| Layer 1: BootShim / Boot Image | 需改 `boot.img` 并绕过 ABL 丢弃 ramdisk | **直接免做**：`BootMenu.efi` 已运行在 LinuxLoader 之前 |
| Layer 2: UEFI 固件 (`Mu-Silicium`) | `pudding` 卡在未公开的 `uefi-pudding` + 需手写 `PuddingUfsDxe` | **直接免做**：原厂 `uefi_a` 已自带 `DisplayDxe` (GOP) / `UFSDxe` / `PartitionDxe` / `Fat` / `XhciDxe`，配合本仓库 `SfbMemFixupLib`（TZ DDR 合并 + UEFI 2.10 `MemoryAttribute`）即可直接引导 `UniXNU.efi` |
| Layer 3: Payload 存储 | 需借用非活动 `boot_b` 塞 64 MiB `PUDDINGESP` | **直接现成**：LUN4 无损保留尾区已规划独立 **512 MiB 4K FAT32 `efi_esp`**（`\EFI\UNIXNU\`）+ **1981 MiB `alt_os`** |
| 崩溃调试 | 无串口只能盲猜 | **免拆机闭环**：`ramoops@0xD7D00000` (2 MiB) 可重启后在 `BootMenu.efi` 屏显或 `fastboot fetch ramoops` 秒抓 |

---

## 2. 同代高通 Oryon 硬件对照表（`SM8750` / `SM8850` / `SM8975`）

| 硬件维度 | SM8750 (`dodge`, 一加 13) | SM8850 (`pudding`, 小米 17) | **SM8975 (`nx819j`, 红魔 12)** | 复用与差异结论 |
| :--- | :--- | :--- | :--- | :--- |
| CPU 核心 | 8x Oryon (2+6) | 8x Oryon | **8x Oryon PartNum 3 (3+3+2, 最高 5.01 GHz)** | 复用 `ArmCpu` + `ArmDTPlatform`；需待 `hwdiag.txt` 确认 `TGran16` |
| 16KB 页 (`TGran16`) | 实测**不支持**（强制 4K Profile） | 使用 `ipados-17.7.11` 4K UEFI Profile | **★ 真机实锤 `TGran16=0x1 (SUPPORTED)`**（`ID_AA64MMFR0_EL1=0x2100122200101024`） | **核弹级利好**：既可直接复用成熟的 4K Profile (`XNU 10063`)，也具备原生 **16KB 页 XNU** 的硬件条件！ |
| GICv3 基址 | Dist `0x16000000` / Redist `0x16080000` | Redist `0x17080000` | **Dist `0x17000000` / Redist `0x17080000`** (`arm,gic-v3`, 含 **GICv3.1 ESPI**) | 与 SM8850 完全一致！ |
| TLMM 基址 | `0x0f100000` | **`0x0f100000`**（下游 DT 写 `0x0f000000` 为坑） | **`0x0f100000`**（已核实上游 `hawi.dtsi`，共 227 GPIO，`ESPI 272`） | **直接避开 `0x0f000000` 偏移大坑！** |
| Timer 频率 | `19.2 MHz` (vtimer PPI 11 = INTID 27) | `19.2 MHz` | **`19.2 MHz`**（mem timer `0x17810000`） | 完全一致 |
| UFS 控制器 | `0x01d84000` | `0x01d84000`（轮询 BSD 驱动 `pudding_ufs.c`） | **`0x01d84000`**（`std`/`ice`/`mcq`, `ESPI 329`, `apps_smmu SID=0x60`） | **★ 关键巧解**：首启复用 `pudding` 的**轮询模式 UFSHCI BSD 驱动**（或先用 `RamBlock`），**完全绕开 GICv3.1 ESPI 329 中断适配卡点**！ |
| 显示 GOP | `1272x2772` DSC CMD | `1220x2656` (`splash@0xfc800000`) | **`1216x2688`** (`splash_region@0xf8c60000`, RM692M0 DSC CMD) | 直接复用 `GopFramebuffer`（由 `hwdiag.txt` 填精确基址与 stride） |
| 触摸屏 | SPI | **Synaptics TCM on QUP4 SE0 SPI** | **Synaptics TCM on `qupv3_4 / spi19@0x01a80000`**（IRQ `tlmm 158`, RST `tlmm 66`, `19.2 MHz`） | **与 SM8850 `pudding` 同款方案**！后期可直接复用 `QcomGeniSpi` + `PaganiInput` |
| GPU | Adreno 830 (`dodge` 已见 scanout) | Adreno 840v2（待定） | Adreno Gen8 (`gen81100`, `0x03d00000`) | 初期禁用 `NATIVE_ADRENO`，先跑 GOP 软件渲染进桌面 |

---

## 3. Format-2 组件复用选型与分阶段路线图

### Stage 1：最小内核点亮与 `launchd` 控制台（最稳切入点）
- **复用 UniXNU 现成组件**（与 `UniXNU-pudding` 对齐）：
  - `ArmDTPlatform` + `ArmCpu` + `SoftwareAES` + `XnuPrelink` + `DarwinBoot` + `GopFramebuffer` + `AppleKeyStoreState` + `RamBlock`（或 `VerifiedRoot`）
- **OS Profile 选择**：
  - 通用兜底（零依赖硬件 16K 页）：`ipados-17.7.11-21H461`（XNU 10063 4 KiB UEFI profile，生态最全、`pudding`/`dodge`/`marble` 均验证）。
  - 若 `hwdiag.txt` 实测 `TGran16 == SUPPORTED`：额外解锁原生 16 KiB 页 profile 评估。
- **排错策略**：将 XNU `serial_putc` / `kprintf` 定向一份到 `ramoops@0xD7D00000`（或通过 `BootProgress` 屏显到 GOP Framebuffer），即使没有物理串口也能实时看到早起每一步 `boot_args` → MMU → `arm_init` → `bsd_init` 进度。

### Stage 2：本地 UFS 持久根卷（绕开 GICv3.1 ESPI 卡点）
- **直接借鉴 `UniXNU-pudding` 方案**：在 XNU 未完成 GICv3.1 ESPI 驱动前，先启用**轮询模式 UFSHCI**（或将 `ShengUfs` 改轮询，SMMU SID 已实测为 `0x60` 与 `ShengUfs` 默认一致），直接读写 LUN4 `alt_os` 分区（或外接大容量/二期扩容分区）。

### Stage 3：交互与外设（触控 + 按键）
- **触控**：复用 `QcomGeniSpi`（基址 `0x01a80000`）对接 Synaptics TCM SPI（供电 `vdd=L4B 1.8V` / `avdd=L14B 3.2V` 由 UEFI/原厂初始化或后续加电源控制，IRQ `TLMM 158`，Reset `TLMM 66`）。
- **按键**：`TLMM` 真实基址 `0x0f100000`（`vol_up = GPIO 101`、`fun_key = GPIO 188`）+ PMIC PON (`pwrkey`/`vol_down`)。

---

## 4. 真机 `hwdiag.txt` 实测回填的动态参数（已全部锁定）

来自 2026-12-05 真机实测 `fastboot oem hwdiag` / `dumps/sm8975_diag/hwdiag.txt`：
1. **`ID_AA64MMFR0_EL1 = 0x2100122200101024`**：**`TGran4=0 / TGran16=1 / TGran64=0` 全支持**，44-bit PA — 原生 16K 与 4K XNU 均可选择！
2. **`ID_AA64ISAR2_EL1 = 0x0010000011005110`**：**`APA3=5 / GPA3=1`（QARMA3 PAC + FEAT_PAuth2 + FPAC 满血支持）** — 满足 UniXNU **`arm64e` (`ipados-27.0.1-24A446` / iOS 27)** 硬件 PAC 门槛！
3. **`CurrentEL = EL1 (0x4)`**：确认 Gunyah EL2 托管下采用 `NO_MONITOR` EL1 入口，配合 `SfbMemFixupLib`。
4. **GOP 精确参数**：`FrameBufferBase = 0xF8C7A000`、`FrameBufferSize = 0xC78000`、`1216 x 2688`、`PixelsPerScanLine = 1216` (`Stride = 4864`)、`BGRA8888 (PixelFormat=1)`。
5. **连续大块物理 RAM 窗口**：`0x08C0000000 .. 0x0A9F000000`（单块连续 **7664 MiB** `EfiConventionalMemory`，外加 `0x0880000000` 761 MiB 等），XNU 与 `DarwinBoot` 加载空间极其充裕。
