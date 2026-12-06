// SPDX-License-Identifier: BSD-2-Clause-Patent
// NX819J (RedMagic 12, SM8975) Stage-4A Adreno 850v2 (0x44051401) GPU Bring-Up Driver.
//
// Controlled by boot-arg `nx-gpu=<level>` (default 2 = safe CX power + clocks + SMMU/GMU/ESPI preflight):
//   0 = disabled
//   1 = read-only preflight (QFPROM speedbin, CMD-DB GPU RPMh table, GCC/GPUCC/GXCLKCTL state)
//   2 = enable GCC GPU clocks + GPUCC CX_GDSC + HUB/GMU/AHB/SMMU clocks + SMMU v500 SMR/CB scan
//       + GMU status readback + GICv3.1 ESPI attach verification (INTID 4464/4465)
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "Nx819jGpu.h"
#include "Nx819jGpuInputs.h"

extern "C" void nx819j_ramoops_tail_puts(const char *s);
extern "C" IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                                      uint32_t *readback, uint64_t *router);
extern "C" IOReturn armcpu_spi_mask(uint32_t intid, bool masked);

namespace {

struct GpuWin {
    IODeviceMemory *mem = nullptr;
    IOMemoryMap *map = nullptr;
    volatile uint8_t *base = nullptr;

    bool open(uint64_t pa, uint64_t len) {
        if (base) return true;
        mem = IODeviceMemory::withRange(pa, len);
        if (!mem) return false;
        map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
        if (!map) {
            mem->release();
            mem = nullptr;
            return false;
        }
        base = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
        return base != nullptr;
    }
    uint32_t r32(uint64_t off) const {
        return *reinterpret_cast<const volatile uint32_t *>(base + off);
    }
    void w32(uint64_t off, uint32_t val) const {
        *reinterpret_cast<volatile uint32_t *>(base + off) = val;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    void setBits(uint64_t off, uint32_t mask) const { w32(off, r32(off) | mask); }
    void clrBits(uint64_t off, uint32_t mask) const { w32(off, r32(off) & ~mask); }
    void close() {
        if (map) { map->release(); map = nullptr; }
        if (mem) { mem->release(); mem = nullptr; }
        base = nullptr;
    }
    ~GpuWin() { close(); }
};

void gpuLog(const char *msg) {
    printf("%s", msg);
    nx819j_ramoops_tail_puts(msg);
}

bool enableBranchVoted(const GpuWin &w, uint64_t reg, bool haltDelayOnly = false) {
    w.setBits(reg, 1u);
    if (haltDelayOnly) {
        IODelay(20);
        return true;
    }
    for (int i = 0; i < 200; ++i) {
        uint32_t v = w.r32(reg);
        if ((v & 0x80000000u) == 0) return true;
        IODelay(25);
    }
    return false;
}

bool enableGdsc(const GpuWin &gpucc, uint64_t gdscr, uint64_t hwCtrl) {
    uint32_t v = gpucc.r32(gdscr);
    if ((v & 0x80000000u) != 0 && (v & 1u) == 0) return true;
    gpucc.w32(gdscr, v & ~1u); // clear SW_COLLAPSE
    for (int i = 0; i < 400; ++i) {
        uint32_t cur = gpucc.r32(gdscr);
        uint32_t hw = hwCtrl ? gpucc.r32(hwCtrl) : 0u;
        if ((cur & 0x80000000u) != 0 || (hw & 0x80000000u) != 0) return true;
        IODelay(50);
    }
    return false;
}

bool updateRcg(const GpuWin &gpucc, uint64_t cmdReg, uint64_t cfgReg, uint32_t cfgVal) {
    gpucc.w32(cfgReg, cfgVal);
    gpucc.w32(cmdReg, gpucc.r32(cmdReg) | 1u); // CMD_UPDATE
    for (int i = 0; i < 200; ++i) {
        if ((gpucc.r32(cmdReg) & 1u) == 0) return true;
        IODelay(20);
    }
    return false;
}

uint32_t lookupCmdDb(const GpuWin &cmddb, size_t len, const char *name) {
    if (len < 0x100 || cmddb.r32(4) != 0x0c0330dbu) return 0;
    uint32_t want0 = 0, want1 = 0;
    char padded[8] = {};
    for (unsigned k = 0; k < 8 && name[k]; ++k) padded[k] = name[k];
    memcpy(&want0, padded, 4);
    memcpy(&want1, padded + 4, 4);
    for (unsigned s = 0; s < 8; ++s) {
        size_t hdrOff = 8 + s * 16;
        uint32_t w0 = cmddb.r32(hdrOff + 0);
        uint32_t w1 = cmddb.r32(hdrOff + 4);
        uint16_t slvId = (uint16_t)(w0 & 0xffffu);
        uint16_t entOff = (uint16_t)(w0 >> 16);
        uint16_t cnt = (uint16_t)(w1 >> 16);
        if (!slvId || !cnt) continue;
        size_t base = 0x90 + entOff;
        for (unsigned i = 0; i < cnt; ++i) {
            size_t e = base + i * 24;
            if (e + 24 > len) break;
            if (cmddb.r32(e) == want0 && cmddb.r32(e + 4) == want1) {
                return cmddb.r32(e + 16);
            }
        }
    }
    return 0;
}

volatile uint32_t gGpuHfiIrqHits = 0;
volatile uint32_t gGpuGmuIrqHits = 0;

void gpuHfiIrqStub(void *) {
    __atomic_fetch_add(&gGpuHfiIrqHits, 1u, __ATOMIC_RELAXED);
    (void)armcpu_spi_mask(NX819J_GPU_IRQ_HFI, true);
}

void gpuGmuIrqStub(void *) {
    __atomic_fetch_add(&gGpuGmuIrqHits, 1u, __ATOMIC_RELAXED);
    (void)armcpu_spi_mask(NX819J_GPU_IRQ_GMU, true);
}

void gpuBringupThread(void *arg, wait_result_t) {
    thread_set_thread_name(current_thread(), "nx819j-gpu");
    const uint32_t level = (uint32_t)(uintptr_t)arg;

    // Wait briefly so early boot / UFS / display settle cleanly first.
    IOSleep(3000);

    char buf[256];
    snprintf(buf, sizeof(buf), "[nx-gpu] Stage-4A Adreno 850v2 (chipid=%08x, ubwc=%u) bring-up level=%u\n",
             NX819J_GPU_CHIP_ID, NX819J_GPU_UBWC_MODE, level);
    gpuLog(buf);

    // 1. Read QFPROM 9-bit gpu_speed_bin + CMD-DB GPU RPMh resource table
    GpuWin qfprom, cmddb;
    uint32_t speedBin = 0xffffffffu;
    if (qfprom.open(NX819J_GPU_PA_QFPROM, NX819J_GPU_SZ_QFPROM)) {
        uint32_t w = qfprom.r32(NX819J_QFPROM_SPEEDBIN_WORD);
        speedBin = (w >> NX819J_QFPROM_SPEEDBIN_SH) & NX819J_QFPROM_SPEEDBIN_MSK;
    }
    if (cmddb.open(NX819J_GPU_PA_CMD_DB, NX819J_GPU_SZ_CMD_DB)) {
        uint32_t gfx = lookupCmdDb(cmddb, NX819J_GPU_SZ_CMD_DB, "gfx.lvl");
        uint32_t gmxc = lookupCmdDb(cmddb, NX819J_GPU_SZ_CMD_DB, "gmxc.lvl");
        uint32_t cx = lookupCmdDb(cmddb, NX819J_GPU_SZ_CMD_DB, "cx.lvl");
        uint32_t mx = lookupCmdDb(cmddb, NX819J_GPU_SZ_CMD_DB, "mx.lvl");
        uint32_t sh0 = lookupCmdDb(cmddb, NX819J_GPU_SZ_CMD_DB, "SH0");
        uint32_t mc0 = lookupCmdDb(cmddb, NX819J_GPU_SZ_CMD_DB, "MC0");
        uint32_t acv = lookupCmdDb(cmddb, NX819J_GPU_SZ_CMD_DB, "ACV");
        uint32_t cn0 = lookupCmdDb(cmddb, NX819J_GPU_SZ_CMD_DB, "CN0");
        snprintf(buf, sizeof(buf),
                 "[nx-gpu] silicon: speedbin=0x%x cmd-db: gfx=%x gmxc=%x cx=%x mx=%x SH0=%x MC0=%x ACV=%x CN0=%x\n",
                 speedBin, gfx, gmxc, cx, mx, sh0, mc0, acv, cn0);
        gpuLog(buf);
    }

    // 2. Map GCC, enable GCC_GPU_CFG_AHB + GCC_GPU_RSC_CORE before touching GPUCC!
    GpuWin gcc, gpucc, gxclk;
    if (!gcc.open(NX819J_GPU_PA_GCC, NX819J_GPU_SZ_GCC) ||
        !gpucc.open(NX819J_GPU_PA_GPUCC, NX819J_GPU_SZ_GPUCC)) {
        gpuLog("[nx-gpu] FAIL: could not map GCC or GPUCC\n");
        thread_terminate(current_thread());
        return;
    }
    uint32_t cfgAhbPre = gcc.r32(NX819J_GCC_GPU_CFG_AHB);
    uint32_t rscCorePre = gcc.r32(NX819J_GCC_GPU_RSC_CORE);
    bool cfgAhbOk = ((cfgAhbPre & 0x80000000u) == 0);
    if (!cfgAhbOk && level >= 2u) {
        cfgAhbOk = enableBranchVoted(gcc, NX819J_GCC_GPU_CFG_AHB);
    }
    if (level >= 2u) {
        (void)enableBranchVoted(gcc, NX819J_GCC_GPU_RSC_CORE);
    }
    if (!cfgAhbOk) {
        snprintf(buf, sizeof(buf), "[nx-gpu] clk-pre: gcc_cfg_ahb=%08x rsc_core=%08x (GPUCC gated, skip read)\n",
                 cfgAhbPre, rscCorePre);
        gpuLog(buf);
        thread_terminate(current_thread());
        return;
    }
    (void)gxclk.open(NX819J_GPU_PA_GXCLKCTL, NX819J_GPU_SZ_GXCLKCTL);

    snprintf(buf, sizeof(buf),
             "[nx-gpu] clk-pre: cfg_ahb=%08x->%08x gpll=%08x gemnoc=%08x smmuv=%08x cx_gdsc=%08x/%08x mxg=%08x ahb=%08x gmu=%08x\n",
             cfgAhbPre, gcc.r32(NX819J_GCC_GPU_CFG_AHB),
             gcc.r32(NX819J_GCC_GPLL0_VOTE), gcc.r32(NX819J_GCC_GPU_GEMNOC_GFX),
             gcc.r32(NX819J_GCC_GPU_SMMU_VOTE), gpucc.r32(NX819J_GPUCC_CX_GDSCR),
             gpucc.r32(NX819J_GPUCC_CX_GDS_HW_CTRL), gpucc.r32(NX819J_GPUCC_MXG_GDSCR),
             gpucc.r32(NX819J_GPUCC_AHB_CLK), gpucc.r32(NX819J_GPUCC_CX_GMU_CLK));
    gpuLog(buf);

    if (level < 2u) {
        thread_terminate(current_thread());
        return;
    }

    // 3. Stage-4A-2: Power on GCC GPU clocks + GPUCC CX_GDSC + HUB/GMU/AHB/SMMU clocks
    gcc.setBits(NX819J_GCC_GPLL0_VOTE, NX819J_GCC_GPU_GPLL0_BIT | NX819J_GCC_GPU_GPLL0_DIV_BIT);
    IODelay(20);
    bool gemnocOk = enableBranchVoted(gcc, NX819J_GCC_GPU_GEMNOC_GFX);
    bool gccSmmuOk = enableBranchVoted(gcc, NX819J_GCC_GPU_SMMU_VOTE);
    bool cxGdscOk = enableGdsc(gpucc, NX819J_GPUCC_CX_GDSCR, NX819J_GPUCC_CX_GDS_HW_CTRL);

    // Enable critical CBCRs & HUB/GMU RCGs (HUB = GPLL0/3 = 200 MHz: src=5, hid_div=5 -> 0x505; GMU = safe XO 19.2 MHz)
    bool hubRcgOk = updateRcg(gpucc, NX819J_GPUCC_HUB_CMD_RCGR, NX819J_GPUCC_HUB_CFG_RCGR, (5u << 8) | 5u);
    bool gmuRcgOk = updateRcg(gpucc, NX819J_GPUCC_GMU_CMD_RCGR, NX819J_GPUCC_GMU_CFG_RCGR, 0u);

    // BRANCH_HALT_DELAY for AHB (per gpucc-hawi.c: no halt bit poll!)
    bool ahbOk = enableBranchVoted(gpucc, NX819J_GPUCC_AHB_CLK, true);
    bool gpuSmmuOk = enableBranchVoted(gpucc, NX819J_GPUCC_SMMU_VOTE_CLK);
    (void)enableBranchVoted(gpucc, NX819J_GPUCC_CXO_AON_CLK);
    (void)enableBranchVoted(gpucc, NX819J_GPUCC_CXO_CLK);
    (void)enableBranchVoted(gpucc, NX819J_GPUCC_RSCC_XO_AON);
    (void)enableBranchVoted(gpucc, NX819J_GPUCC_RSCC_HUB_AON);
    (void)enableBranchVoted(gpucc, NX819J_GPUCC_CB_CLK);
    (void)enableBranchVoted(gpucc, NX819J_GPUCC_SLEEP_CLK);
    bool hubAonOk = enableBranchVoted(gpucc, NX819J_GPUCC_HUB_AON_CLK);
    bool hubCxOk = enableBranchVoted(gpucc, NX819J_GPUCC_HUB_CX_INT_CLK);
    bool memnocOk = enableBranchVoted(gpucc, NX819J_GPUCC_MEMNOC_GFX_CLK);
    bool cxGmuOk = enableBranchVoted(gpucc, NX819J_GPUCC_CX_GMU_CLK);

    snprintf(buf, sizeof(buf),
             "[nx-gpu] clk-post: gem=%d gsm=%d cx=%d hrcg=%d grcg=%d ahb=%d smmu=%d haon=%d hcx=%d mnoc=%d gmu=%d (cx=%08x/%08x ahb=%08x gmu=%08x)\n",
             gemnocOk, gccSmmuOk, cxGdscOk, hubRcgOk, gmuRcgOk, ahbOk, gpuSmmuOk, hubAonOk, hubCxOk, memnocOk, cxGmuOk,
             gpucc.r32(NX819J_GPUCC_CX_GDSCR), gpucc.r32(NX819J_GPUCC_CX_GDS_HW_CTRL),
             gpucc.r32(NX819J_GPUCC_AHB_CLK), gpucc.r32(NX819J_GPUCC_CX_GMU_CLK));
    gpuLog(buf);

    // 4. GPU SMMU v500 read-only inventory (only when CX GDSC + SMMU vote clocks are ON)
    if (cxGdscOk && gpuSmmuOk) {
        GpuWin smmu;
        if (smmu.open(NX819J_GPU_PA_SMMU, NX819J_GPU_SZ_SMMU)) {
            uint32_t scr0 = smmu.r32(0x000);
            uint32_t idr0 = smmu.r32(0x020);
            uint32_t idr1 = smmu.r32(0x024);
            uint32_t idr2 = smmu.r32(0x028);
            uint32_t numSmrg = idr0 & 0xffu;
            uint32_t numCb = idr1 & 0xffu;
            uint32_t validSmrMask = 0;
            for (uint32_t i = 0; i < numSmrg && i < 16u; ++i) {
                if (smmu.r32(0x800u + 4u * i) & 0x80000000u) {
                    validSmrMask |= (1u << i);
                }
            }
            snprintf(buf, sizeof(buf),
                     "[nx-gpu] smmu-v500: scr0=%08x idr0=%08x idr1=%08x idr2=%08x smrg=%u cb=%u active_smr=%04x\n",
                     scr0, idr0, idr1, idr2, numSmrg, numCb, validSmrMask);
            gpuLog(buf);
        }
    }

    // 5. GMU + RSCC + CX_MISC live register readback (only when CX + AHB + GMU clocks are ON)
    if (cxGdscOk && ahbOk && cxGmuOk) {
        GpuWin gmu, rscc, cxMisc;
        if (gmu.open(NX819J_GPU_PA_GMU, NX819J_GPU_SZ_GMU) &&
            rscc.open(NX819J_GPU_PA_RSCC, NX819J_GPU_SZ_RSCC) &&
            cxMisc.open(NX819J_GPU_PA_CX_MISC, NX819J_GPU_SZ_CX_MISC)) {
            uint32_t sysrst = gmu.r32(NX819J_GMU_CM3_SYSRESET);
            uint32_t fwRes = gmu.r32(NX819J_GMU_FW_INIT_RESULT);
            uint32_t hfiSt = gmu.r32(NX819J_GMU_HFI_CTRL_STATUS);
            uint32_t gfxSt = gmu.r32(NX819J_GMU_GFX_PWR_CLK_STS);
            uint32_t rpmhSt = gmu.r32(NX819J_GMU_RPMH_PWR_STATE);
            uint32_t aoIrq = gmu.r32(NX819J_GMU_AO_HOST_INTR_STS);
            uint32_t rsccBusy = rscc.r32(NX819J_RSCC_SEQ_BUSY_DRV0);
            uint32_t gxGdsc = gxclk.base ? gxclk.r32(NX819J_GXCLKCTL_GX_GDSCR) : 0u;
            snprintf(buf, sizeof(buf),
                     "[nx-gpu] gmu-pre: sysrst=%08x fw_res=%08x hfi=%08x gfx_pwr=%08x rpmh=%08x ao_irq=%08x rscc=%08x gx_gdsc=%08x\n",
                     sysrst, fwRes, hfiSt, gfxSt, rpmhSt, aoIrq, rsccBusy, gxGdsc);
            gpuLog(buf);
        }
    }

    // 6. Verify GICv3.1 ESPI attach on HFI (4464) & GMU (4465), then mask cleanly until Stage-4A-3 cold-start
    uint32_t rbHfi = 0, rbGmu = 0;
    uint64_t rtHfi = 0, rtGmu = 0;
    IOReturn rcHfi = armcpu_spi_attach(NX819J_GPU_IRQ_HFI, false, gpuHfiIrqStub, nullptr, &rbHfi, &rtHfi);
    if (rcHfi == kIOReturnSuccess) (void)armcpu_spi_mask(NX819J_GPU_IRQ_HFI, true);
    IOReturn rcGmu = armcpu_spi_attach(NX819J_GPU_IRQ_GMU, false, gpuGmuIrqStub, nullptr, &rbGmu, &rtGmu);
    if (rcGmu == kIOReturnSuccess) (void)armcpu_spi_mask(NX819J_GPU_IRQ_GMU, true);
    snprintf(buf, sizeof(buf),
             "[nx-gpu] espi-check: hfi(%u) rc=%#x rb=%04x rt=%llx | gmu(%u) rc=%#x rb=%04x rt=%llx\n",
             NX819J_GPU_IRQ_HFI, rcHfi, rbHfi, (unsigned long long)rtHfi,
             NX819J_GPU_IRQ_GMU, rcGmu, rbGmu, (unsigned long long)rtGmu);
    gpuLog(buf);

    thread_terminate(current_thread());
}

volatile uint32_t gGpuStarted = 0;

}  // namespace

extern "C" void nx819j_gpu_start(void) {
    uint32_t level = 2u;
    (void)PE_parse_boot_argn("nx-gpu", &level, sizeof(level));
    if (level == 0u) {
        return;
    }
    if (__atomic_exchange_n(&gGpuStarted, 1u, __ATOMIC_ACQ_REL) != 0u) {
        return;
    }
    thread_t th = nullptr;
    if (kernel_thread_start(gpuBringupThread, (void *)(uintptr_t)level, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
        printf("[nx-gpu] Stage-4A Adreno 850v2 bring-up thread launched (level=%u)\n", level);
    }
}
