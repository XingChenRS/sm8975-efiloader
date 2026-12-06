# SM8975 (`NX819J`) 主线 Linux 7.4+ (Arch Linux ARM) 首启指南

本目录存放面向 **RedMagic NX819J (Qualcomm SM8975 / Hawi)** 的主线 Linux 7.4+ 设备树与首启配置，配合根仓库的 `BootMenu.efi`（`SfbMemFixupLib` + `ramoops` 调试闭环）和 LUN4 无损保留尾区（`efi_esp` 512 MiB + `alt_os` 1981 MiB）使用，**完全不修改 Android 分区与 `userdata`**。

---

## 1. 准备工作流总览

```text
[1] 实机抓 hwdiag.txt  ──▶  核对 GOP FrameBufferBase/Stride + TGran16(16K页)
        │
        ▼
[2] LUN4 无损划尾区    ──▶  dist/multiboot-gpt/rawprogram4_multiboot_dual_gpt_only.xml (只写12扇区)
        │
        ▼
[3] 1秒刷 4K FAT32 ESP ──▶  fastboot flash efi_esp dist/multiboot-gpt/efi_esp_4k.simg
        │
        ▼
[4] 编 Linux 7.4+ & DTB──▶  拷贝 Image.efi + hawi-redmagic-nx819j.dtb + initramfs 到 efi_esp
        │
        ▼
[5] BootMenu.efi 启动  ──▶  Volumes & EFI Browser -> [FAT] efi_esp -> 启动 GRUB / systemd-boot / Image.efi
        │
        └─ 若早期崩溃：强制重启按音量下 -> [DBG] Ramoops Crash Log (0xD7D00000) 或 fastboot fetch ramoops
```

---

## 2. 一键生成并刷入 4K 扇区 FAT32 `efi_esp`

无需在 Windows 下折腾 4K 扇区格式化，直接离线生成 4K 扇区标准 FAT32 Android Sparse 镜像（约 1 MiB）并通过 `Superfastboot` 秒刷：

```powershell
# 生成 512 MiB (4K扇区) FAT32 Sparse 镜像，内置 /EFI/BOOT, /EFI/LINUX, /EFI/UNIXNU, /DTBS
python tools/mk_efi_esp_4k.py --size-mib 512 --out dist/multiboot-gpt/efi_esp_4k.simg

# 在 LUN4 无损 GPT 生效后，通过 Superfastboot 刷入 efi_esp
fastboot flash efi_esp dist/multiboot-gpt/efi_esp_4k.simg
fastboot oem refresh
```

刷完后在 `BootMenu.efi` 进入 `Volumes & EFI Browser`，即可看到 `[FAT ] efi_esp (LUN 4)`；此后可通过 `USB Mass Storage` → `Export a Partition` → `LUN 4` → `efi_esp` (`RW`) 在 Windows/Linux 直接当作普通 FAT32 U 盘拷贝内核、DTB 与引导程序。

---

## 3. 编译主线 Linux 7.4+ 内核与 `hawi-redmagic-nx819j.dtb`（Linux / WSL2）

1. **拉取上游内核（Linux 7.4+，已内置 `hawi.dtsi` 与 `hawi-mtp.dts`）**：
   ```bash
   git clone --depth=1 https://git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git -b v7.4
   cp linux/dts/hawi-redmagic-nx819j.dts /path/to/linux/arch/arm64/boot/dts/qcom/
   ```
   并在 `arch/arm64/boot/dts/qcom/Makefile` 中追加：
   ```makefile
   dtb-$(CONFIG_ARCH_QCOM) += hawi-redmagic-nx819j.dtb
   ```

2. **用实机 `hwdiag.txt` 回填 GOP 精确参数**：
   打开 `dumps/sm8975_diag/hwdiag.txt` 中的 `[2] UEFI GOP FRAMEBUFFER` 段，核对 `hawi-redmagic-nx819j.dts` 中 `framebuffer@f8c60000` 的：
   - `reg` 起始地址（匹配 `FrameBufferBase`）
   - `stride`（匹配 `PixelsPerScanLine * 4`）
   - `format`（`RGBA8888` 对应 `"a8b8g8r8"`，`BGRA8888` 对应 `"a8r8g8b8"`）

3. **交叉编译关键 Kconfig 必选项**（`make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- defconfig` 基础上确认开启）：
   - `CONFIG_EFI=y`, `CONFIG_EFI_STUB=y`, `CONFIG_FB_SIMPLE=y` 或 `CONFIG_DRM_SIMPLEDRM=y`
   - `CONFIG_PSTORE=y`, `CONFIG_PSTORE_CONSOLE=y`, `CONFIG_PSTORE_RAM=y`（**开启后所有内核 `printk` 自动写入 `0xD7D00000`，免串口调试神器**）
   - `CONFIG_CLK_HAWI_GCC=y`, `CONFIG_CLK_HAWI_TCSRCC=y`, `CONFIG_INTERCONNECT_QCOM_HAWI=y`
   - `CONFIG_SCSI_UFS_QCOM=y`, `CONFIG_PHY_QCOM_QMP_UFS=y`, `CONFIG_PHY_QCOM_M31_EUSB2=y`, `CONFIG_PHY_QCOM_QMP_COMBO=y`
   - `CONFIG_USB_DWC3=y`, `CONFIG_USB_DWC3_QCOM=y`, `CONFIG_USB_CONFIGFS_RNDIS=y` / `CONFIG_USB_ETH=y`（USB 虚拟网卡 SSH 登录）
   - `CONFIG_SERIAL_QCOM_GENI=y`, `CONFIG_SERIAL_QCOM_GENI_CONSOLE=y`
   - `CONFIG_EXT4_FS=y`, `CONFIG_VFAT_FS=y`, `CONFIG_FRAMEBUFFER_CONSOLE=y`

4. **编译产物**：
   ```bash
   make -j$(nproc) ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- Image qcom/hawi-redmagic-nx819j.dtb
   ```

5. **离线提取本机签名固件（供 `remoteproc` / ADSP / CDSP / Modem / `pmic-glink` USB-C PD 复用）**：
   ```powershell
   python tools/extract_qcom_fw.py --out dist/linux-firmware
   ```
   将生成的 `dist/linux-firmware/qcom/hawi/` 拷贝至 Linux 根分区的 `/lib/firmware/qcom/hawi/` 即可（ADSP/CDSP/Modem/IPA/SoCCP `.mbn` 路径与上游 `hawi-mtp.dts` 100% 匹配）。

---

## 4. 首启内核命令行与免串口排错闭环

在 `efi_esp` 中使用 `GRUB`（`grubaa64.efi`）或 `systemd-boot` 启动（加载外部 DTB）：

```text
linux /EFI/LINUX/Image root=PARTLABEL=alt_os rw rootwait clk_ignore_unused pd_ignore_unused regulator_ignore_unused efi=novamap console=tty0 console=ttyMSM0,115200n8 earlycon loglevel=7
devicetree /DTBS/hawi-redmagic-nx819j.dtb
```

- **实时适配进度与已知问题台账**：详见 [../docs/BRINGUP_STATUS.md](../docs/BRINGUP_STATUS.md) 第 3 节（当前 `7.4.0-rc5` 已跑通 8 核 SMP + `efifb0` + `ramoops` 至 `10.62s`，正在收敛 `pmic-spmi 1-0d` 与 `qcom-rpmh-regulator` 调压问题）。
- **为什么必须同时带 `clk_ignore_unused pd_ignore_unused regulator_ignore_unused`**：防止内核在 `late_initcall` 阶段关闭 UEFI 初始化好的 Display/DSI 时钟导致 `simple-framebuffer` 黑屏。
- **为什么带 `efi=novamap`**：部分高通 UEFI Runtime Services 在 `SetVirtualAddressMap` 后易发异常，早期 bring-up 禁用虚拟映射最稳。
- **零串口排错**：如果屏幕没亮或卡死，长按电源强制重启并按住音量下进 `BootMenu.efi`，直接进 `[DBG] Hardware & Ramoops Diag` → `Ramoops Crash Log (0xD7D00000)` 屏显查看，或进 `Superfastboot` 执行：
  ```powershell
  python tools/sfb_fetch.py ramoops -o dumps/ramoops_crash.bin
  ```
  即可秒拿完整内核崩溃日志！
