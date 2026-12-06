# SM8975 (`Hawi` / RedMagic `NX819J`) 多系统通用硬件基线手册

> 本文档汇总自实机只读探测、`images/logfs.img`、`images/uefi_a.img`、`images/rawprogram*.xml` 以及 2026 年 10–12 月 Linux 7.4 主线 `hawi.dtsi` 上游代码，作为 **主线 Linux (Arch Linux ARM)**、**UniXNU (iOS/iPadOS)** 与 **WoA** 三条路线的共用硬件事实基线。

---

## 1. 平台标识与启动安全链

| 项目 | 实测值 | 备注 |
| :--- | :--- | :--- |
| 机型 / 代号 | RedMagic `NX819J`（红魔 12） | `ZteBoardIdDxe: board id=2, rf id=1` |
| SoC / 高通代号 | **SM8975** / **`Hawi`**（Android `art`） | Chip Ver `2.0`，`Platform: MTP`, `Subtype: 0` |
| 原厂系统与内核 | Android 17 / `6.18.21-android17-5-...-4k` | **真机 `hwdiag` 实锤**：`ID_AA64MMFR0_EL1 = 0x2100122200101024`，**`TGran4=0 / TGran16=1 / TGran64=0` 三档页粒度全部硬件支持！**（44-bit PA） |
| UEFI 固件版本 | `7.0.261023.BOOT.OSSUEFI.3.2-00003.1-HAWI-1` | **真机 `hwdiag` 实锤**：`ACPI=NO / SMBIOS=NO / FDT=NO`（12 项 ConfigTable 仅含 `MemoryAttributesTable` 及厂商表） |
| 启动特权链 | `XBL` → `BL31` (`0xd8194000`) → `QSEE` (`0xd825d000`) → **`QHEE / Gunyah EL2`** (`0x80000000`, `Hyp v1`) → `UEFI` → `HLOS (EL1)` | **真机 `hwdiag` 实锤**：`CurrentEL = EL1 (0x4)`；`ID_AA64PFR0_EL1 = 0x1101210123111111` (`GIC=3, SVE=1`)，`ID_AA64PFR1_EL1 = 0x11010021` (`BTI=1, SME=1`)，**`ID_AA64ISAR2_EL1 = 0x0010000011005110` (`APA3=5, GPA3=1` → 满血 QARMA3 PAC + FPAC 支持！满足 UniXNU `arm64e` 硬件门槛)** |
| PSCI / SMC | `arm,sdei-1.0` + `qcom,scm-v1.1` + PSCI | 核间唤醒与电源域均走标准 PSCI / SCM |

---

## 2. CPU、中断与时钟基线

### CPU 拓扑（8 核 Qualcomm Oryon PartNum 3）

| 核心 | `MIDR_EL1` | 主线 Linux 7.4 `compatible` | 实测频率范围 | 关键 ISA 特性 |
| :---: | :---: | :--- | :---: | :--- |
| `cpu0..2` | `0x512f0031` | `qcom,oryon-3-2` | `0.288 – 3.744 GHz` | `fp asimd aes pmull sha1/2/3/512 crc32` |
| `cpu3..5` | `0x511f0031` | `qcom,oryon-3-1` | `0.288 – 4.032 GHz` | `sve sve2 sme (i8i32/f16f32/b16f32/f32f32)` |
| `cpu6..7` | `0x510f0031` | `qcom,oryon-3-0` | `0.288 – 5.0112 GHz` | `paca pacg bti rng ecv lrcpc3 faminmax` |

### 中断控制器与定时器（★ 多系统关键差异点）

| 组件 | 物理基址 | 大小 | 说明与移植注意点 |
| :--- | :---: | :---: | :--- |
| **GICv3.1 Distributor** | `0x17000000` | `0x10000` | `arm,gic-v3` |
| **GICv3.1 Redistributor** | `0x17080000` | `0x200000` | 8 核（每核 stride 待与 `hawi.dtsi` 二次核对） |
| **Qualcomm PDC** | `0x0b220000` / `0x179600f0` | `0x10000` / `0xf4` | `qcom,hawi-pdc`, `qcom,pdc` |
| **ARM Arch Timer** | `0x17810000` (mem) | `0x1000` | `19.2 MHz` (`CNTFRQ_EL0`)，Virtual Timer PPI |
| **GICv3.1 Extended SPI (`GIC_ESPI`)** | — | — | **★ 重要**：SM8975 核心外设广泛使用 **ESPI**（硬件 `INTID = 4096 + N`），例如：UFS = `ESPI 329`、Debug UART7 = `ESPI 899`、触控 SPI20 = `ESPI 920`。Linux 7.4 主线原生支持；**UniXNU 和 WoA 必须显式适配 GICv3.1 ESPI！** |

---

## 3. 内存图与关键保留内存 (`reserved-memory`)

- **物理 DDR**：`12 GiB`（`0x300000000`），TZ 可用 `12075 MiB`（`0x2F2B1D000`）。
- **UEFI 内存修补**：本仓库 `BootMenu.efi` 在启动外部 `.efi` 前会自动启用 `SfbMemFixupLib`（通过 `EFI_RAMPARTITION_PROTOCOL` 合并完整 TZ DDR 到 `GetMemoryMap`，并安装 UEFI 2.10 `EFI_MEMORY_ATTRIBUTE_PROTOCOL`）。
- **关键保留内存区（切勿在 Linux DTS / UniXNU ADT / WoA 中覆盖）**：

| 区域名称 | 物理基址 | 大小 | 用途 |
| :--- | :---: | :---: | :--- |
| `gunyah_hyp_region` | `0x80000000` | `0x00E00000` (14 MiB) | Gunyah EL2 Hypervisor |
| `smem_region` | `0x82700000` | — | Qualcomm SMEM 共享内存 |
| `uefi_log_region` | `0x81ce4000` | — | UEFI 内存日志 |
| `xbl_ramdump_region` | `0xd7800000` | — | XBL Ramdump |
| **`ramoops@D7D00000`** | **`0xD7D00000`** | **`0x00200000` (2 MiB)** | **★ 真机实测 `MAPPED`**：已通过 `sfb_fetch.py` @ `25.64 MiB/s` 直接抓出 504 KB 上次内核控制台日志！ |
| `tfa_region` | `0xd8194000` | — | ARM TF-A BL31 |
| `qtee_region` | `0xd825d000` | — | QTEE / TrustZone |
| **`splash_region` / GOP FB** | **`0xF8C60000` / FB `0xF8C7A000`** | **`0x02B00000` / FB `0xC78000`** | **★ 真机实测精确 GOP 参数**：`FrameBufferBase=0xF8C7A000`（`+0x1A000` 偏移），`1216×2688`，`Stride=4864`，`PixelFormat=1 (BGRA8888)` |
| 高地址大块连续 RAM | `0x08C0000000` | `0x01DF000000` (**7664 MiB**) | UEFI `EfiConventionalMemory` 单块连续 7.5 GiB（另有 `0x0880000000` 761 MiB 等） |

---

## 4. 核心外设基址、驱动与固件清单

| 子系统 | 硬件型号 / 实测特征 | 物理基址 / 中断 / IOMMU | 主线 Linux 7.4+ 状态 | UniXNU 参考组件 |
| :--- | :--- | :--- | :--- | :--- |
| **GCC 时钟** | Hawi Global Clock Controller | `0x00100000` | **已进主线** (`CLK_HAWI_GCC`, `CLK_HAWI_TCSRCC`, `CLK_HAWI_GPUCC`) | 由 UEFI 保持开启 |
| **TLMM GPIO** | Hawi Pinctrl (227 GPIOs) | **`0x0f100000`** (`ESPI 272`，注：Android 下游 DT 写 `0x0f000000` 带 `+0x100000` 内部偏移，裸机/UniXNU 务必用 `0x0f100000`!) | **已进主线** (`hawi.dtsi`) | 需避开 `0x0f000000` 偏移坑 |
| **SPMI / PMIC** | 8 颗 PMIC (`pmk8850`/`pmh0101`/`pmh0104`/`pmh0110`/`pmd8028`/`pmih0108`/`pmr735d`/`pm8010`) | `0x0c400000`（与公版 `hawi-mtp.dts` 100% 重合） | **已进主线** (`hawi-mtp.dts` + `pmh0104-hawi.dtsi`) | `ShengPlatformPower` 参考 |
| **UFS 4.10 存储** | `XBSTOR XBUSC1B19A9TF2` 256GB (Gear5 L2) | UFSHCI `0x01d84000` (`std`/`ice`/`mcq`), PHY `0x01d80000`, `ESPI 329`, `apps-smmu SID=0x0060` | **已进主线** (`qcom,hawi-ufshc` + `qcom,hawi-qmp-ufs-phy`) | 参考 SM8850 `pudding` 轮询 UFSHCI 绕开 ESPI 329（SID `0x60` 吻合） |
| **USB 3 / Type-C** | Synopsys DWC3 + `eUSB2` + `QMP USB3/DP` + `pmih0108` repeater (`L15B`/`L5B`) | DWC3 `0x0a600000`, eUSB2 `0x00fe3000`, QMP `0x00fe8000` | **已进主线** (`hawi-mtp.dts` 已配 `pmic-glink` + `otg`) | 初期优先 GOP + RamBlock/UFS |
| **显示 (GOP / DSI)** | `RM692M0 6.85"` `1216x2688` DSC CMD (60/120/185Hz) | UEFI GOP `splash_region@0xF8C60000` | Stage 1：`simple-framebuffer` 开箱即亮；Stage 3：DRM/MSM + DSC 面板驱动 | `GopFramebuffer` 直接复用 UEFI GOP |
| **触摸屏** | **Synaptics TCM (`synaptics,tcm-spi`)** | `qupv3_4` → `spi19@0x01a80000` (`ESPI 920`), IRQ `TLMM 158`, RST `TLMM 66`, `vdd=L4B (1.8V)`, `avdd=L14B (3.2V)`, `19.2 MHz` | 主线 `qcom-geni-spi` + 移植社区 `synaptics_tcm_spi` 驱动 | 与 SM8850 `pudding` 同款，复用 `QcomGeniSpi` + `PaganiInput` |
| **Wi-Fi / PCIe** | Qualcomm **Fig (`17cb:1111`)** (PCIe0) | PCIe0 `0x01c00000` (`wake=104`, `rst=102`), 固件全在 `images/modem_a.img:/image/fig/` (`amss20.bin`/`bdwlan.*`/`phy_ucode20.elf`) | `qcom,hawi-pcie` **已进主线**；需跟进 `ath12k` 对 `Fig (17cb:1111)` 支持 | 后期研究 / USB 网卡优先 |
| **GPU** | **Adreno 850v2** (`qcom,adreno-gpu-gen8-11-1`, `chipid=0x44051401`, 3-slice, `ubwc-mode=6`, MAL=32B) | KGSL `0x03d00000` (`0x40000`), RSCC `0x03d50000`, GPUCC `0x03d90000`, GMU `0x03d37000` (`0x68000`) + `0x03d40000`, SMMU `0x03da0000` (`qsmmu-v500`, SID `0/1/2/5`), IRQs 全走 **ESPI** (`kgsl=364`, `cx=144`, `hfi=368`, `gmu=369`) | `CLK_HAWI_GPUCC` 已进 7.4，跟进 Mesa `a8xx` / `A850` Turnip | Stage-2 GOP 软合成；Stage-4 路线见 [`UNIXNU_STAGE2_TO_GPU_KB.md`](UNIXNU_STAGE2_TO_GPU_KB.md) |
| **调试串口** | GENI Debug UART7 (`chosen/stdout-path`) | `0x00a9c000` (`qupv3_1`), `ESPI 899` | **已进主线** (`hawi-mtp.dts` 已启用 `serial0 = &uart7`) | XNU 串口 + `ramoops` 双保险 |
| **按键 & 风扇 & 外设** | `vol_up` (`TLMM 101`), `fun_key` (`TLMM 188`), `soc_fan` (`pmh0101` en=`gpio10`, pwm=`gpio6` 25kHz, tach=`TLMM 214`), `aw882xx@0x34/0x35`, `goodix_fp` (`TLMM 99/215`, `L7M`) | `tlmm@0x0f100000` + `pmh0101@1` | `vol_up`/`vol_down` 已在 `hawi-mtp.dts`；`fun_key` 已合入 `hawi-redmagic-nx819j.dts` | GPIO/PMIC 按键 |

---

## 5. 下一阶段实机验证与双轨 Bring-up 清单

### 第 0 步：实机抓取首份 `hwdiag`（一锤定音确认 16K 页与 GOP 精确参数）
刷入最新编译的 `dist/redmagic-sm8975/full/qmcs-redmagic-sm8975-full.img` 后，开机按音量下进入菜单：
1. 进入 `Superfastboot`，在 PC 执行：
   ```powershell
   python tools/sfb_fetch.py --diag-bundle dumps/sm8975_diag
   ```
2. 检查 `dumps/sm8975_diag/hwdiag.txt` 中的关键实锤：
   - `16KB (TGran16): SUPPORTED` 还是 `NOT SUPPORTED` → 直接决定 UniXNU 选 **原生 16K XNU** 还是 **4K UEFI Profile (`XNU 10063`)**！
   - `CurrentEL`: 确认 UEFI 实测运行在 `EL1` 还是 `EL2`！
   - `GOP FrameBufferBase` / `PixelsPerScanLine` / `PixelFormat` → 直接填入 Linux `simple-framebuffer` 与 UniXNU `GopFramebuffer` 配置！

### 轨道 A（优先推进，最稳最快）：主线 Linux 7.4+ (Arch Linux ARM)
1. 应用 LUN4 无损 `dual` GPT，在 `efi_esp`（512 MiB FAT32）部署 `systemd-boot` / `GRUB`（或直接 `BootMenu.efi` 浏览器启动 EFI-stub `Image.efi`）。
2. 基于 Linux 7.4+ `arch/arm64/boot/dts/qcom/hawi-mtp.dts` 派生 `hawi-redmagic-nx819j.dts`：
   - 填入 `hwdiag.txt` 实测的 `simple-framebuffer` 基址/分辨率/stride；
   - 配置 `ramoops@0xD7D00000`（2 MiB console）实现免串口抓取内核启动日志；
   - 启用 `ufs_mem_hc`、`usb_1_dwc3`、`gpio_keys`、`uart7`。
3. 在 `alt_os`（1.94 GiB EXT4）写入 Arch Linux ARM 最小 rootfs，验证首启亮屏 + USB RNDIS SSH 登录 + 8 核满血运行。

### 轨道 B（并行跟进）：UniXNU (`nx819j` Format-2)
1. 根据 `hwdiag.txt` 的 `TGran16` 与 `CurrentEL` 结论选定 UniXNU OS Profile（参考 SM8850 `pudding` 与 SM8750 `dodge`/`ace6` 的 Format-2 结构）。
2. 直接复用现有 `BootMenu.efi` + 原厂 SM8975 UEFI 链式加载 `UniXNU.efi` + `DarwinBoot`（跳过 BootShim 与 Mu-Silicium UEFI 移植）。
3. 阶段目标：`XNU` 入口 + `ramoops` 串口日志输出 → `GopFramebuffer` 亮屏 → `RamBlock` 进 `launchd` → 补齐 GICv3.1 `ESPI 329` 适配 `NativeUfs`（SMMU SID `0x60`）。
