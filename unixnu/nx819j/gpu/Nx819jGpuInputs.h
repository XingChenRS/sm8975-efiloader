// SPDX-License-Identifier: BSD-2-Clause-Patent
// RedMagic 12 (NX819J, Qualcomm SM8975 / Hawi) Adreno 850v2 (gen8-11-1) hardware inputs.
// All physical windows, GICv3.1 ESPI INTIDs, GCC/GPUCC/GXCLKCTL offsets, QFPROM speed-bin,
// ZAP reserved-memory, and OPP tables verified directly from:
//   - images/vendor_boot_a.img DTB[0] (qcom,adreno-gpu-gen8-11-1)
//   - mainline Linux 7.4 drivers/clk/qcom/gpucc-hawi.c & gcc-hawi.c
//   - mainline Linux 7.4 arch/arm64/boot/dts/qcom/hawi.dtsi
#pragma once
#include <stdint.h>

// Identity
#define NX819J_GPU_CHIP_ID          0x44051401u
#define NX819J_GPU_GMU_CHIP_ID      0x08110100u
#define NX819J_GPU_UBWC_MODE        6u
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
#define NX819J_QFPROM_SPEEDBIN_SH   19u  // byte +0x142 = bit 16, +3 = bit 19
#define NX819J_QFPROM_SPEEDBIN_MSK  0x1ffu

// GCC GPU clock offsets (gcc-hawi.c)
#define NX819J_GCC_GPLL0_VOTE       0x52000u
#define NX819J_GCC_GPU_GPLL0_BIT    (1u << 15)
#define NX819J_GCC_GPU_GPLL0_DIV_BIT (1u << 16)
#define NX819J_GCC_GPU_CFG_AHB      0x71004u
#define NX819J_GCC_GPU_GEMNOC_GFX   0x71010u
#define NX819J_GCC_GPU_RSC_CORE     0x7101cu
#define NX819J_GCC_GPU_SMMU_VOTE    0x7d000u

// GPUCC offsets (gpucc-hawi.c)
#define NX819J_GPUCC_PLL0           0x0000u
#define NX819J_GPUCC_SMMU_VOTE_CLK  0x7000u
#define NX819J_GPUCC_RSCC_XO_AON    0x9004u
#define NX819J_GPUCC_CXO_AON_CLK    0x9008u
#define NX819J_GPUCC_CX_GDSCR       0x9080u
#define NX819J_GPUCC_CX_GDS_HW_CTRL 0x9094u
#define NX819J_GPUCC_AHB_CLK        0x90bcu // BRANCH_HALT_DELAY (no halt bit poll!)
#define NX819J_GPUCC_SLEEP_CLK      0x90ccu
#define NX819J_GPUCC_CX_GMU_CLK     0x90d4u
#define NX819J_GPUCC_CXO_CLK        0x90e4u
#define NX819J_GPUCC_HUB_CX_INT_CLK 0x90e8u
#define NX819J_GPUCC_MEMNOC_GFX_CLK 0x90ecu
#define NX819J_GPUCC_GMU_CMD_RCGR   0x9318u
#define NX819J_GPUCC_GMU_CFG_RCGR   0x931cu
#define NX819J_GPUCC_CB_CLK         0x93a4u
#define NX819J_GPUCC_RSCC_HUB_AON   0x93e8u
#define NX819J_GPUCC_HUB_AON_CLK    0x93ecu
#define NX819J_GPUCC_HUB_CMD_RCGR   0x93f0u
#define NX819J_GPUCC_HUB_CFG_RCGR   0x93f4u
#define NX819J_GPUCC_MXG_GDSCR      0x961cu
#define NX819J_GPUCC_MXG_XO_CLK     0x9704u

// GXCLKCTL offset (qcom,hawi-gxclkctl @ 0x03d64000)
#define NX819J_GXCLKCTL_GX_GDSCR    0x4024u

// Gen8 GMU register byte offsets relative to GMU base 0x03d37000
// (DWORD offsets relative to GPU 0x03d00000: byte_off = dword*4 - 0x37000)
#define NX819J_GMU_REG(dw)          (((uint64_t)(dw) * 4ULL) - 0x37000ULL)
#define NX819J_GMU_GFX_PWR_CLK_STS  NX819J_GMU_REG(0x1f7e8u) // 0x46fa0
#define NX819J_GMU_RPMH_PWR_STATE   NX819J_GMU_REG(0x1f7e9u) // 0x46fa4
#define NX819J_GMU_CM3_SYSRESET     NX819J_GMU_REG(0x1f800u) // 0x47000
#define NX819J_GMU_CM3_BOOT_CFG     NX819J_GMU_REG(0x1f801u) // 0x47004
#define NX819J_GMU_FW_INIT_RESULT   NX819J_GMU_REG(0x1f81cu) // 0x47070
#define NX819J_GMU_HFI_CTRL_STATUS  NX819J_GMU_REG(0x1f980u) // 0x47600
#define NX819J_GMU_AO_HOST_INTR_STS NX819J_GMU_REG(0x23b05u) // 0x57c14
#define NX819J_GMU_AHB_FENCE_R0     NX819J_GMU_REG(0x23b11u) // 0x57c44

// RSCC offset relative to 0x03d50000
#define NX819J_RSCC_SEQ_BUSY_DRV0   0x0104u
