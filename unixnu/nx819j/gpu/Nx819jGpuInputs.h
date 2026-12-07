// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 XingChenRS <https://github.com/XingChenRS>
// RedMagic 12 (NX819J, Qualcomm SM8975 / Hawi) Adreno 850v2 (gen8-11-1) hardware inputs.
// All physical windows, GICv3.1 ESPI INTIDs, GCC/GPUCC/GXCLKCTL offsets, QFPROM speed-bin,
// ZAP reserved-memory, SMMU-v500, and Gen8 GMU/HFI registers verified directly from:
//   - images/vendor_boot_a.img DTB[0] (qcom,adreno-gpu-gen8-11-1)
//   - mainline Linux 7.4 drivers/clk/qcom/gpucc-hawi.c, gcc-hawi.c, clk-alpha-pll.c
//   - mainline Linux 7.4 arch/arm64/boot/dts/qcom/hawi.dtsi
//   - real release/nx819j-gpu-fw/gen81100_gmu.bin block table
#pragma once
#include <stdint.h>

// Identity (qcom,adreno-gpu-gen8-11-1: ADRENO_GMU_REV(8, 11, 1) = 0x080b0100 -> gen81100_gmu.bin tbl 0x1d874, pll_type=7)
#define NX819J_GPU_CHIP_ID          0x44051401u
#define NX819J_GPU_GMU_CHIP_ID      0x080b0100u
#define NX819J_GPU_UBWC_MODE        7u
#define NX819J_GPU_MIN_ACCESS_LEN   32u

// Physical MMIO & reserved memory windows
#define NX819J_GPU_PA_KGSL          0x03d00000ULL
#define NX819J_GPU_SZ_KGSL          0x00040000ULL
#define NX819J_GPU_PA_GMU           0x03d37000ULL
#define NX819J_GPU_SZ_GMU           0x00068000ULL
#define NX819J_GPU_PA_GMU_AO        0x03d40000ULL
#define NX819J_GPU_SZ_GMU_AO        0x00010000ULL
#define NX819J_GPU_PA_RSCC          0x03d50000ULL
#define NX819J_GPU_SZ_RSCC          0x00010000ULL
#define NX819J_GPU_PA_CX_DBGC       0x03d61000ULL
#define NX819J_GPU_SZ_CX_DBGC       0x00003000ULL
#define NX819J_GPU_PA_GXCLKCTL      0x03d64000ULL
#define NX819J_GPU_SZ_GXCLKCTL      0x00006000ULL
#define NX819J_GPU_PA_GPUCC         0x03d90000ULL
#define NX819J_GPU_SZ_GPUCC         0x00010000ULL
#define NX819J_GPU_PA_CX_MISC       0x03d9e000ULL
#define NX819J_GPU_SZ_CX_MISC       0x00002000ULL
#define NX819J_GPU_PA_SMMU          0x03da0000ULL
#define NX819J_GPU_SZ_SMMU          0x00040000ULL

#define NX819J_GPU_PA_GCC           0x00100000ULL
#define NX819J_GPU_SZ_GCC           0x00080000ULL
#define NX819J_GPU_PA_QFPROM        0x221c8000ULL
#define NX819J_GPU_SZ_QFPROM        0x00001000ULL
#define NX819J_GPU_PA_CMD_DB        0x81c60000ULL
#define NX819J_GPU_SZ_CMD_DB        0x00020000ULL
#define NX819J_GPU_PA_SMEM          0x82700000ULL
#define NX819J_GPU_SZ_SMEM          0x00400000ULL
#define NX819J_GPU_PA_ZAP           0x9959c000ULL
#define NX819J_GPU_SZ_ZAP           0x00004000ULL
#define NX819J_GPU_PA_RSC_DRV2      0x18920000ULL
#define NX819J_GPU_SZ_RSC_DRV2      0x00010000ULL
#define NX819J_GPU_PA_AOSS_QMP      0x0c300000ULL
#define NX819J_GPU_SZ_AOSS_QMP      0x00000400ULL
#define NX819J_GPU_PA_TSENS0        0x0c22b000ULL
#define NX819J_GPU_SZ_TSENS0        0x00001000ULL

// GICv3.1 Extended SPIs (INTID = 4096 + ESPI_N)
#define NX819J_GPU_IRQ_KGSL         (4096u + 364u) // 4460
#define NX819J_GPU_IRQ_CX_HOST      (4096u + 144u) // 4240
#define NX819J_GPU_IRQ_HFI          (4096u + 368u) // 4464
#define NX819J_GPU_IRQ_GMU          (4096u + 369u) // 4465
#define NX819J_GPU_IRQ_SMMU_GLOBAL  (4096u + 738u) // 4834
#define NX819J_GPU_IRQ_SMMU_CB0     (4096u + 742u) // 4838
#define NX819J_GPU_IRQ_SMMU_CB1     (4096u + 743u) // 4839
#define NX819J_GPU_IRQ_SMMU_CB2     (4096u + 744u) // 4840
#define NX819J_GPU_IRQ_SMMU_CB3     (4096u + 745u) // 4841

// SMMU Stream IDs (qcom,qsmmu-v500)
#define NX819J_GPU_SID_USER         0u
#define NX819J_GPU_SID_LPAC         1u
#define NX819J_GPU_SID_SECURE       2u
#define NX819J_GPU_SID_GMU          5u

// QFPROM gpu_speed_bin@142 (bits 3..11 = 9 bits)
#define NX819J_QFPROM_SPEEDBIN_WORD 0x140u
#define NX819J_QFPROM_SPEEDBIN_SH   19u
#define NX819J_QFPROM_SPEEDBIN_MSK  0x1ffu

// GCC GPU clock offsets (gcc-hawi.c)
#define NX819J_GCC_GPLL0_VOTE        0x52000u
#define NX819J_GCC_GPU_GPLL0_BIT     (1u << 15)
#define NX819J_GCC_GPU_GPLL0_DIV_BIT (1u << 16)
#define NX819J_GCC_GPU_CFG_AHB       0x71004u
#define NX819J_GCC_GPU_GEMNOC_GFX    0x71010u
#define NX819J_GCC_GPU_RSC_CORE      0x7101cu
#define NX819J_GCC_GPU_SMMU_VOTE     0x7d000u

// GPUCC PLL0 (CLK_ALPHA_PLL_TYPE_TAYCAN_EHA_T == TAYCAN_ELU, 788.0 MHz per gpucc-hawi.c)
#define NX819J_GPUCC_PLL0_MODE       0x0000u // bit0 OUTCTRL, bit2 RESET_N, bit31 LOCK_DET
#define NX819J_GPUCC_PLL0_OPMODE     0x0004u // 0 STANDBY, 1 RUN
#define NX819J_GPUCC_PLL0_STATE      0x0008u
#define NX819J_GPUCC_PLL0_STATUS     0x000cu
#define NX819J_GPUCC_PLL0_L_VAL      0x0010u // 0x29 | (0x44 << 16)
#define NX819J_GPUCC_PLL0_ALPHA_VAL  0x0014u // 0xaaa
#define NX819J_GPUCC_PLL0_USER_CTL   0x0018u // 0x0 -> |= 0x7 on lock
#define NX819J_GPUCC_PLL0_USER_CTL_U 0x001cu // 0x2
#define NX819J_GPUCC_PLL0_CFG_CTL    0x0020u // 0xa5c400e7
#define NX819J_GPUCC_PLL0_CFG_CTL_U  0x0024u // 0x0a8060e0
#define NX819J_GPUCC_PLL0_CFG_CTL_U1 0x0028u // 0xf51dea20

// GPUCC offsets (gpucc-hawi.c)
#define NX819J_GPUCC_SMMU_VOTE_CLK   0x7000u
#define NX819J_GPUCC_RSCC_XO_AON     0x9004u
#define NX819J_GPUCC_CXO_AON_CLK     0x9008u
#define NX819J_GPUCC_DEMET_CLK       0x9010u
#define NX819J_GPUCC_CX_BCR          0x907cu
#define NX819J_GPUCC_CX_GDSCR        0x9080u
#define NX819J_GPUCC_CX_CFG_GDSCR    0x9084u
#define NX819J_GPUCC_CX_GDS_HW_CTRL  0x9094u
#define NX819J_GPUCC_AHB_CLK         0x90bcu // BRANCH_HALT_DELAY
#define NX819J_GPUCC_SLEEP_CLK       0x90ccu
#define NX819J_GPUCC_CX_GMU_CLK      0x90d4u
#define NX819J_GPUCC_CXO_CLK         0x90e4u
#define NX819J_GPUCC_HUB_CX_INT_CLK  0x90e8u
#define NX819J_GPUCC_MEMNOC_GFX_CLK  0x90ecu
#define NX819J_GPUCC_CX_ACCU_SHIFT   0x9104u
#define NX819J_GPUCC_GMU_BCR         0x9314u
#define NX819J_GPUCC_GMU_CMD_RCGR    0x9318u
#define NX819J_GPUCC_GMU_CFG_RCGR    0x931cu
#define NX819J_GPUCC_CB_CLK          0x93a4u
#define NX819J_GPUCC_RSCC_HUB_AON    0x93e8u
#define NX819J_GPUCC_HUB_AON_CLK     0x93ecu
#define NX819J_GPUCC_HUB_CMD_RCGR    0x93f0u
#define NX819J_GPUCC_HUB_CFG_RCGR    0x93f4u
#define NX819J_GPUCC_MXG_BCR         0x9618u
#define NX819J_GPUCC_MXG_GDSCR       0x961cu
#define NX819J_GPUCC_MXG_XO_CLK      0x9704u
#define NX819J_GPUCC_MXG_AHB_CLK     0x9744u

// GXCLKCTL offset (qcom,hawi-gxclkctl @ 0x03d64000)
#define NX819J_GXCLKCTL_GX_GDSCR     0x4024u

// GPU window 0x03d00000: byte_off = dword * 4
#define NX819J_GPU_REG(dw)           ((uint64_t)(dw) * 4ULL)
// GX-domain RBBM registers (ONLY read after OOB_GPU + GX_PWR_CLK_STS[1:0]==0!)
#define NX819J_RBBM_STATUS           NX819J_GPU_REG(0x00012u)
#define NX819J_RBBM_STATUS1          NX819J_GPU_REG(0x00013u)
// GBIF (CX side)
#define NX819J_GBIF_CX_CONFIG        NX819J_GPU_REG(0x03c00u)
#define NX819J_GBIF_QSB_SIDE0        NX819J_GPU_REG(0x03c03u)
#define NX819J_GBIF_QSB_SIDE1        NX819J_GPU_REG(0x03c04u)
#define NX819J_GBIF_QSB_SIDE2        NX819J_GPU_REG(0x03c05u)
#define NX819J_GBIF_QSB_SIDE3        NX819J_GPU_REG(0x03c06u)
#define NX819J_GBIF_HALT             NX819J_GPU_REG(0x03c45u)

// Gen8 GMU register byte offsets relative to GMU base 0x03d37000
// (DWORD offsets relative to GPU 0x03d00000: byte_off = dword*4 - 0x37000)
#define NX819J_GMU_REG(dw)           (((uint64_t)(dw) * 4ULL) - 0x37000ULL)
#define NX819J_GMU_ITCM_START        NX819J_GMU_REG(0x1b400u) // PA 0x03d6d000, 16 KiB
#define NX819J_GMU_DTCM_START        NX819J_GMU_REG(0x1c400u) // PA 0x03d71000, 16 KiB
#define NX819J_GMU_DTCM_CORE_VER     NX819J_GMU_REG(0x1d3f8u)
#define NX819J_GMU_DTCM_PWR_VER      NX819J_GMU_REG(0x1d3fau)
#define NX819J_GMU_DTCM_HFI_VER      NX819J_GMU_REG(0x1d3fcu)
#define NX819J_GMU_ICACHE_CFG        NX819J_GMU_REG(0x1f400u)
#define NX819J_GMU_DCACHE_CFG        NX819J_GMU_REG(0x1f401u)
#define NX819J_GMU_SYS_BUS_CFG       NX819J_GMU_REG(0x1f40fu)
#define NX819J_GMU_MRC_GBIF_QOS      NX819J_GMU_REG(0x1f50bu)
#define NX819J_GMU_GFX_PWR_CLK_STS   NX819J_GMU_REG(0x1f7e8u) // 0x46fa0
#define NX819J_GMU_RPMH_PWR_STATE    NX819J_GMU_REG(0x1f7e9u) // 0x46fa4
#define NX819J_GMU_CX_FAL_INTF       NX819J_GMU_REG(0x1f7ecu)
#define NX819J_GMU_CX_FALNEXT_INTF   NX819J_GMU_REG(0x1f7edu)
#define NX819J_GMU_CM3_SYSRESET      NX819J_GMU_REG(0x1f800u) // 0x47000
#define NX819J_GMU_CM3_BOOT_CFG      NX819J_GMU_REG(0x1f801u) // 0x47004
#define NX819J_GMU_FW_INIT_RESULT    NX819J_GMU_REG(0x1f81cu) // 0x47070
#define NX819J_GMU_CM3_CFG           NX819J_GMU_REG(0x1f82du)
#define NX819J_GMU_AO_COUNTER_LO     NX819J_GMU_REG(0x1f840u)
#define NX819J_GMU_AO_COUNTER_HI     NX819J_GMU_REG(0x1f841u)
#define NX819J_GMU_HFI_CTRL_STATUS   NX819J_GMU_REG(0x1f980u) // 0x47600
#define NX819J_GMU_HFI_QTBL_INFO     NX819J_GMU_REG(0x1f984u)
#define NX819J_GMU_HFI_QTBL_ADDR     NX819J_GMU_REG(0x1f985u)
#define NX819J_GMU_HFI_CTRL_INIT     NX819J_GMU_REG(0x1f986u)
#define NX819J_GMU_G2H_INTR_CLR      NX819J_GMU_REG(0x1f991u)
#define NX819J_GMU_G2H_INTR_INFO     NX819J_GMU_REG(0x1f992u)
#define NX819J_GMU_G2H_INTR_MASK     NX819J_GMU_REG(0x1f993u)
#define NX819J_GMU_H2G_INTR_SET      NX819J_GMU_REG(0x1f994u)
#define NX819J_GMU_GENERAL_8         NX819J_GMU_REG(0x1f9c8u)
#define NX819J_GMU_GENERAL_9         NX819J_GMU_REG(0x1f9c9u)
#define NX819J_GMU_GENERAL_10        NX819J_GMU_REG(0x1f9cau)
#define NX819J_GMU_GENERAL_11        NX819J_GMU_REG(0x1f9cbu)
#define NX819J_GMU_AO_HOST_INTR_CLR  NX819J_GMU_REG(0x23b04u)
#define NX819J_GMU_AO_HOST_INTR_STS  NX819J_GMU_REG(0x23b05u) // 0x57c14
#define NX819J_GMU_AO_HOST_INTR_MSK  NX819J_GMU_REG(0x23b06u)
#define NX819J_GMU_RSCC_CTRL_REQ     NX819J_GMU_REG(0x23b07u)
#define NX819J_GMU_RSCC_CTRL_ACK     NX819J_GMU_REG(0x23b08u)
#define NX819J_GMU_AHB_FENCE_R0      NX819J_GMU_REG(0x23b11u) // 0x57c44

// RSCC offsets relative to 0x03d50000
#define NX819J_RSCC_STATUS0_DRV0     0x0010u
#define NX819J_RSCC_SEQ_BUSY_DRV0    0x0404u

// CX_MISC offsets relative to 0x03d9e000
#define NX819J_CX_MISC_AO_CNTR_LO    0x0200u
#define NX819J_CX_MISC_AO_CNTR_HI    0x0204u
#define NX819J_CX_MISC_GFX_PWR_STS   0x020cu
#define NX819J_CX_MISC_SW_FUSE_VAL   0x1000u

// GMU CB2 VA addresses
#define NX819J_GMU_VA_PERSIST        0x60000000u
#define NX819J_GMU_VA_LOG            0x60004000u
#define NX819J_GMU_LOG_BYTES         0x00004000u
#define NX819J_GMU_VA_HFI            0x60008000u
#define NX819J_GMU_HFI_BYTES         0x00004000u
