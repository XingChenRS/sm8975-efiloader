// SPDX-License-Identifier: BSD-2-Clause-Patent
// NX819J (RedMagic 12, SM8975) Stage-4A Adreno 850v2 (0x44051401) GPU Bring-Up Driver (R14).
//
// Controlled by boot-arg `nx-gpu=<level>` (default 2 = safe CX + PLL0 788MHz + GMU clk + SMMU/GMU readback):
//   0 = disabled
//   1 = read-only preflight (QFPROM speedbin, CMD-DB ARC/BCM tables, GCC/GPUCC state)
//   2 = Stage-4A-2b: GCC clocks + GPUCC CX_GDSC + GPU_CC_PLL0 (Taycan EHA-T 788 MHz) + GMU_RCG +
//       all critical CBCRs + SMMU v500 scan + live GMU/RSCC/CX_MISC/GX_GDSCR readback + ESPI 4464/4465
//   3 = Stage-4A-3: all of level 2 + SMMU CB2 (SID 5, 4K AArch64 page tables for GMU DDR/PERSIST/LOG/HFI)
//       + gen81100_gmu.bin TCM/DDR load + Gen8 CM3 cold-start (B1..B8) + HFI_CTRL_INIT ready check
//   4 = Stage-4A-4: all of level 3 + SCM GPU_INIT_REGS + host CN0 vote + Gen8 HFI startup (M1 perf table,
//       M2 BW table, M5 IFPC=0, M6 CORE_FW_START, M8 START, M9 GX_BW_PERF_VOTE) + OOB_GPU_SET +
//       GX GDSC power-on confirmation + live RBBM_STATUS silicon readback!
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "Nx819jGpu.h"
#include "A830Cp.h"
#include "A830Fence.h"
#include "A830Irq.h"
#include "A830Profile.h"
#include "A830Regs.h"
#include "A830Smmu.h"
#include "Adreno830Status.h"
#include "AdrenoPM4.h"
#include "NativeAdrenoABI.h"
#include "NativeAdrenoGpuContext.h"
#include "NativeAdrenoPublish.h"
#include "NativeAdrenoRing.h"
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoTimer.h"
#include "Nx819jGpuFwSlot.h"
#include "Nx819jGpuInputs.h"
#include "Nx819jRpmh.h"
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void nx819j_ramoops_tail_puts(const char *s);
extern "C" void native_adreno_accelerator_static_init(void) __asm__("__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp");
extern "C" IOService *native_adreno_accelerator_allocate(void);
extern "C" unsigned native_adreno_accelerator_instance_size(void);
extern "C" IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                                      uint32_t *readback, uint64_t *router);
extern "C" IOReturn armcpu_spi_mask(uint32_t intid, bool masked);

// Telemetry exported by NativeAdrenoPublish.cpp & zzy-native-gpu-addon-mount.patch
extern "C" {
struct Nx819jMetalDiagView {
    uint32_t opens, busy, bad, closes, reports, property_reads, foreign_opens, foreign_type, name_reads, calls, last_selector, last_status;
    uint32_t ext_entries, ext_selector, ext_status, ext_in, ext_out, tunnel_calls, probes, sel_bits[8], mb_maps, mb_calls, marks_total, marks[16];
    uint32_t chk_macf, chk_res, chk_type, type_pass_lo, type_pass_hi, attach_status, inflight, inflight_since_calls, forced_unmaps;
    char opener[3][17];
    char reader[3][17];
    char name_reader[17];
    char starter[3][17];
    char report[64];
    char report2[64];
    uint32_t grants;
};
extern Nx819jMetalDiagView native_adreno_metal_diag;
extern volatile uint32_t native_adreno_ngp_stats[5];
extern volatile uint32_t native_adreno_wc_enabled;
extern char native_adreno_metal_rows[48][96];
extern volatile uint32_t native_adreno_metal_rows_seq;
extern volatile int native_gpu_addon_stage;
extern volatile int native_gpu_addon_status;
extern volatile int native_gpu_addon_files;
extern volatile int native_gpu_addon_written;
extern volatile int native_gpu_addon_same;
extern volatile int native_gpu_addon_failed;
extern volatile int native_gpu_addon_error;
}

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
        // Explicit register store (never str wzr) for hypervisor-emulated SMMU/GMU safety
        uint32_t v = val;
        volatile uint32_t *p = reinterpret_cast<volatile uint32_t *>(base + off);
        __asm__ volatile("str %w0, [%1]" :: "r"(v), "r"(p) : "memory");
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

void cleanDcacheRange(const void *ptr, size_t bytes) {
    uintptr_t p = reinterpret_cast<uintptr_t>(ptr) & ~uintptr_t(63);
    uintptr_t end = reinterpret_cast<uintptr_t>(ptr) + bytes;
    for (; p < end; p += 64) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

uint64_t nowUs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000ull;
}

// IODelay(1..50) goes through delay_for_interval and, once ml_delay_should_spin
// is false, blocks on a coalesced timer for 5-30 ms. Fence polling must not do that.
void spinUs(uint32_t us) {
    if (!us) return;
    uint64_t t0 = 0, t1 = 0;
    const uint64_t ticks = ((uint64_t)us * 192ull + 9ull) / 10ull;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(t0));
    do {
        __asm__ volatile("yield\n\tmrs %0, cntpct_el0" : "=r"(t1));
    } while ((t1 - t0) < ticks);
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
    // Match Linux gpucc-hawi.c (en_rest=2, en_few=2, clk_dis=0xf -> 0x22f000, RETAIN_FF_ENABLE=BIT(11))
    // and Sm8750GpuPower.c:297.
    uint32_t v = gpucc.r32(gdscr);
    v = (v & ~0x00fff007u) | 0x0022f000u; // clear SW_COLLAPSE (bit 0) & set wait timers
    gpucc.w32(gdscr, v);
    IODelay(2);
    bool on = false;
    for (int i = 0; i < 400; ++i) {
        uint32_t cur = gpucc.r32(gdscr);
        uint32_t hw = hwCtrl ? gpucc.r32(hwCtrl) : 0u;
        if ((cur & 0x80000000u) != 0 || (hw & 0x80000000u) != 0) {
            on = true;
            break;
        }
        IODelay(50);
    }
    if (on) {
        IODelay(2);
        gpucc.setBits(gdscr, 1u << 11); // RETAIN_FF_ENABLE
    }
    return on;
}

// clk_rcg2_shared_ops exact sequence (Sm8750GpuPower.c:181-194):
// force ROOT_EN -> wait ROOT_OFF==0 -> update CFG (preserving unrelated bits) -> UPDATE -> wait -> release ROOT_EN.
bool updateRcg(const GpuWin &gpucc, uint64_t cmdReg, uint64_t cfgReg, uint32_t cfgVal, bool /*unused*/ = false) {
    gpucc.setBits(cmdReg, 1u << 1); // CMD_ROOT_EN
    for (int i = 0; i < 100; ++i) {
        if ((gpucc.r32(cmdReg) & 0x80000000u) == 0) break;
        IODelay(10);
    }
    uint32_t cfg = (gpucc.r32(cfgReg) & ~0x0010371fu) | (cfgVal & 0x0010371fu);
    gpucc.w32(cfgReg, cfg);
    gpucc.setBits(cmdReg, 1u); // CMD_UPDATE
    bool ok = false;
    for (int i = 0; i < 200; ++i) {
        if ((gpucc.r32(cmdReg) & 1u) == 0) {
            ok = true;
            break;
        }
        IODelay(10);
    }
    gpucc.clrBits(cmdReg, 1u << 1); // release CMD_ROOT_EN
    return ok;
}

// Vote ALL THREE SM8975 gpucc@3d90000 supplies (vdd_gmxc, vdd_mx, vdd_cx) via apps_rsc DRV-2:
// verified from vendor_boot_a.img DTB[0] (/soc/clock-controller@3d90000).
int voteGpuCxMxArc(uint32_t *outHlvl) {
    uint32_t gmxcAddr = 0, mxAddr = 0, cxAddr = 0;
    uint32_t gmxcLen = 0, mxLen = 0, cxLen = 0;
    uint8_t gmxcAux[32] = {}, mxAux[32] = {}, cxAux[32] = {};
    if (nx819j_cmddb_find("gmxc.lvl", &gmxcAddr, nullptr, gmxcAux, sizeof(gmxcAux), &gmxcLen) != 0 ||
        nx819j_cmddb_find("mx.lvl", &mxAddr, nullptr, mxAux, sizeof(mxAux), &mxLen) != 0 ||
        nx819j_cmddb_find("cx.lvl", &cxAddr, nullptr, cxAux, sizeof(cxAux), &cxLen) != 0) {
        return -19;
    }
    auto findHlvl = [](const uint8_t *aux, uint32_t len, uint16_t minVlvl) -> uint32_t {
        uint32_t last = 1u;
        for (uint32_t i = 0; i + 1u < len && i < 32u; i += 2u) {
            uint16_t vl = (uint16_t)(aux[i] | ((uint16_t)aux[i + 1u] << 8));
            if (i > 0 && vl == 0) break;
            last = i / 2u;
            if (vl >= minVlvl) return last;
        }
        return last;
    };
    const uint32_t gmxcHlvl = findHlvl(gmxcAux, gmxcLen, 0x80u);
    const uint32_t mxHlvl = findHlvl(mxAux, mxLen, 0x80u);
    const uint32_t cxHlvl = findHlvl(cxAux, cxLen, 0x80u);
    if (outHlvl) *outHlvl = (gmxcHlvl << 16) | (mxHlvl << 8) | cxHlvl;
    const Nx819jRpmhCmd cmds[3] = {
        {gmxcAddr, gmxcHlvl}, // GMXC (powers gpu_cc_mxg_gdsc & gmu_mx)
        {mxAddr, mxHlvl},     // MX leads CX when raising
        {cxAddr, cxHlvl},     // CX (powers gpu_cc_cx_gdsc & gmu_cx)
    };
    Nx819jRpmhResult res = {};
    return nx819j_rpmh_send_active(cmds, 3u, 0x7u, &res);
}

// Configure & lock GPU_CC_PLL0 (CLK_ALPHA_PLL_TYPE_TAYCAN_EHA_T == TAYCAN_ELU, 788.0 MHz).
// Exact sequence from Linux drivers/clk/qcom/gpucc-hawi.c + clk-alpha-pll.c (clk_lucid_evo_pll_configure/enable).
bool enableGpuCcPll0(const GpuWin &gpucc, uint32_t *outMode) {
    uint32_t mode = gpucc.r32(NX819J_GPUCC_PLL0_MODE);
    const bool alreadyLocked = ((mode & 0x80000001u) == 0x80000001u) &&
                               (gpucc.r32(NX819J_GPUCC_PLL0_OPMODE) == 1u);
    if (!alreadyLocked) {
        // L = 0x29, CAL_L = 0x44 (TRION_PLL_CAL_VAL << 16) -> 788.0 MHz
        gpucc.w32(NX819J_GPUCC_PLL0_L_VAL, 0x00440029u);
        gpucc.w32(NX819J_GPUCC_PLL0_ALPHA_VAL, 0x00000aaau);
        gpucc.w32(NX819J_GPUCC_PLL0_CFG_CTL, 0xa5c400e7u);
        gpucc.w32(NX819J_GPUCC_PLL0_CFG_CTL_U, 0x0a8060e0u);
        gpucc.w32(NX819J_GPUCC_PLL0_CFG_CTL_U1, 0xf51dea20u);
        gpucc.w32(NX819J_GPUCC_PLL0_USER_CTL, 0x00000000u);
        gpucc.w32(NX819J_GPUCC_PLL0_USER_CTL_U, 0x00000002u);

        gpucc.clrBits(NX819J_GPUCC_PLL0_MODE, 1u);        // OUTCTRL = 0
        gpucc.w32(NX819J_GPUCC_PLL0_OPMODE, 0u);          // STANDBY
        gpucc.setBits(NX819J_GPUCC_PLL0_MODE, 1u << 2);   // RESET_N = 1
        gpucc.w32(NX819J_GPUCC_PLL0_OPMODE, 1u);          // RUN

        bool locked = false;
        for (int i = 0; i < 500; ++i) {
            mode = gpucc.r32(NX819J_GPUCC_PLL0_MODE);
            if (mode & 0x80000000u) {
                locked = true;
                break;
            }
            IODelay(10);
        }
        if (!locked) {
            if (outMode) *outMode = mode;
            return false;
        }
        gpucc.setBits(NX819J_GPUCC_PLL0_USER_CTL, 0x7u);  // PLL_OUT_MASK
        gpucc.setBits(NX819J_GPUCC_PLL0_MODE, 1u);        // OUTCTRL = 1
        mode = gpucc.r32(NX819J_GPUCC_PLL0_MODE);
    }
    if (outMode) *outMode = mode;
    return (mode & 0x80000001u) == 0x80000001u;
}

void dumpCmdDbGpuTables() {
    char buf[256];
    const char *arcs[4] = {"gfx.lvl", "gmxc.lvl", "cx.lvl", "mx.lvl"};
    for (unsigned a = 0; a < 4u; ++a) {
        uint32_t addr = 0, auxLen = 0;
        uint16_t slv = 0;
        uint8_t aux[32] = {};
        if (nx819j_cmddb_find(arcs[a], &addr, &slv, aux, sizeof(aux), &auxLen) == 0) {
            size_t pos = (size_t)snprintf(buf, sizeof(buf), "[nx-gpu] arc %s=%x(n=%u):",
                                          arcs[a], addr, auxLen / 2u);
            for (unsigned i = 0; i + 1u < auxLen && i < 32u; i += 2u) {
                uint16_t vl = (uint16_t)(aux[i] | ((uint16_t)aux[i + 1u] << 8));
                if (i > 0 && vl == 0) break;
                int n = snprintf(buf + pos, sizeof(buf) - pos, " %x", vl);
                if (n > 0 && pos + (size_t)n < sizeof(buf) - 2u) pos += (size_t)n;
            }
            snprintf(buf + pos, sizeof(buf) - pos, "\n");
            gpuLog(buf);
        }
    }
    const char *bcms[4] = {"SH0", "MC0", "ACV", "CN0"};
    size_t pos = (size_t)snprintf(buf, sizeof(buf), "[nx-gpu] bcm:");
    for (unsigned b = 0; b < 4u; ++b) {
        uint32_t addr = 0, auxLen = 0;
        uint16_t slv = 0;
        uint8_t aux[16] = {};
        if (nx819j_cmddb_find(bcms[b], &addr, &slv, aux, sizeof(aux), &auxLen) == 0) {
            uint32_t unit = (auxLen >= 4u) ? (uint32_t)(aux[0] | (aux[1] << 8) | (aux[2] << 16) | (aux[3] << 24)) : 0u;
            uint16_t width = (auxLen >= 6u) ? (uint16_t)(aux[4] | (aux[5] << 8)) : 0u;
            uint8_t vcd = (auxLen >= 7u) ? aux[6] : 0u;
            int n = snprintf(buf + pos, sizeof(buf) - pos, " %s=%x(u=%u,w=%u,v=%u)",
                             bcms[b], addr, unit, width, vcd);
            if (n > 0 && pos + (size_t)n < sizeof(buf) - 2u) pos += (size_t)n;
        }
    }
    snprintf(buf + pos, sizeof(buf) - pos, "\n");
    gpuLog(buf);
}

// --- Stage-4A-3: Minimal self-contained 4K AArch64 SMMU CB2 (SID 5) page table for GMU ---
struct ContigBuf {
    IOBufferMemoryDescriptor *md = nullptr;
    uint8_t *va = nullptr;
    uint64_t pa = 0;
    size_t size = 0;

    bool alloc(size_t bytes) {
        size_t aligned = (bytes + 0xfffu) & ~size_t(0xfffu);
        // SM8975 DRAM lives at 36-bit 0x8C0000000; never constrain with a 32-bit physical mask!
        md = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task,
            (IOOptionBits)(kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone),
            aligned, 4096u);
        if (!md) return false;
        va = static_cast<uint8_t *>(md->getBytesNoCopy());
        IOByteCount segLen = 0;
        pa = md->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
        if (!va || !pa || (pa & 0xfffu) != 0u || segLen < aligned) {
            md->release();
            md = nullptr;
            va = nullptr;
            pa = 0;
            return false;
        }
        memset(va, 0, aligned);
        cleanDcacheRange(va, aligned);
        size = aligned;
        return true;
    }
};

// Covers GMU 32-bit VA space: L1[0] (0x00000000..0x3fffffff) & L1[1] (0x40000000..0x7fffffff),
// with L3 tables for 0x00000000..0x001fffff, 0x00200000..0x003fffff, and 0x60000000..0x601fffff.
struct GmuCb2Space {
    ContigBuf l1;
    ContigBuf l2_lo; // covers 0x00000000..0x3fffffff
    ContigBuf l2_hi; // covers 0x40000000..0x7fffffff
    ContigBuf l3_0;  // 0x00000000..0x001fffff (ICACHE 0x4000, DDR 0x100000)
    ContigBuf l3_1;  // 0x00200000..0x003fffff (DDR 0x200000, 0x300000)
    ContigBuf l3_60; // 0x60000000..0x601fffff (PERSIST, LOG, HFI)

    bool initTables() {
        if (!l1.alloc(4096) || !l2_lo.alloc(4096) || !l2_hi.alloc(4096) ||
            !l3_0.alloc(4096) || !l3_1.alloc(4096) || !l3_60.alloc(4096)) {
            return false;
        }
        auto *pL1 = reinterpret_cast<uint64_t *>(l1.va);
        auto *pL2Lo = reinterpret_cast<uint64_t *>(l2_lo.va);
        auto *pL2Hi = reinterpret_cast<uint64_t *>(l2_hi.va);
        pL1[0] = (l2_lo.pa & 0x0000fffffffff000ULL) | 0x3ULL;
        pL1[1] = (l2_hi.pa & 0x0000fffffffff000ULL) | 0x3ULL;
        pL2Lo[0] = (l3_0.pa & 0x0000fffffffff000ULL) | 0x3ULL;
        pL2Lo[1] = (l3_1.pa & 0x0000fffffffff000ULL) | 0x3ULL;
        pL2Hi[256] = (l3_60.pa & 0x0000fffffffff000ULL) | 0x3ULL; // 0x60000000 - 0x40000000 = 0x20000000 = 256 * 2MiB
        cleanDcacheRange(l1.va, 4096);
        cleanDcacheRange(l2_lo.va, 4096);
        cleanDcacheRange(l2_hi.va, 4096);
        return true;
    }

    bool mapRange(uint32_t iova, uint64_t pa, size_t bytes, uint64_t pteFlags = 0xf03ULL) {
        // MAIR0 idx0 = NC (0x44), AP=0b00 (EL1 RWX — NEVER AP=0b01 which forces implicit PXN=1 and faults CM3 ICACHE!),
        // SH=0b11 (Inner Shareable), AF=1 (bit10), nG=1 (bit11), PXN=0, UXN=0 -> 0x0000000000000f03ULL
        for (size_t off = 0; off < bytes; off += 4096u) {
            uint32_t va = iova + (uint32_t)off;
            uint64_t *l3 = nullptr;
            uint32_t idx = (va >> 12) & 0x1ffu;
            if (va < 0x00200000u) {
                l3 = reinterpret_cast<uint64_t *>(l3_0.va);
            } else if (va < 0x00400000u) {
                l3 = reinterpret_cast<uint64_t *>(l3_1.va);
            } else if (va >= 0x60000000u && va < 0x60200000u) {
                l3 = reinterpret_cast<uint64_t *>(l3_60.va);
            } else {
                return false;
            }
            l3[idx] = ((pa + off) & 0x0000fffffffff000ULL) | pteFlags;
        }
        cleanDcacheRange(l3_0.va, 4096);
        cleanDcacheRange(l3_1.va, 4096);
        cleanDcacheRange(l3_60.va, 4096);
        return true;
    }

    bool programSmmuCb2(const GpuWin &smmu, uint32_t idr1) {
        const uint32_t globalPages = 2u << ((idr1 >> 28) & 7u);
        const uint32_t cb = 2u; // CB2 for GMU (avoid CB1!)
        const uint32_t slot = 1u; // SMR slot 1 (skip slot 2 reserved for TZ)
        const uint32_t asid = cb + 1u;
        const uint32_t cbOff = (globalPages + cb) * 0x1000u;

        // 1. Reset CB2 & clear faults
        smmu.w32(cbOff + 0x000u, 0u);          // SCTLR = 0
        smmu.w32(cbOff + 0x058u, 0xc00001feu); // FSR clear
        // 2. GR1 CBAR[2] & CBA2R[2]
        smmu.w32(0x1000u + 0x800u + 4u * cb, 1u);          // CBA2R: VA64
        smmu.w32(0x1000u + 4u * cb, 0x0001f300u);          // CBAR: S1_TRANS_S2_BYPASS | WB | NSH
        // 3. ACTLR / TCR2 / TCR / MAIR / TTBR0
        smmu.w32(cbOff + 0x004u, 0x00000303u); // ACTLR
        smmu.w32(cbOff + 0x010u, 0x00038011u); // TCR2: PASIZE=36, AS=16b, SEP=UPSTREAM
        smmu.w32(cbOff + 0x030u, 0x80803520u); // TCR: T0SZ=32, WBWA, IS, TG0=4K, EPD1=1, TG1=4K
        smmu.w32(cbOff + 0x038u, 0x0000ff44u); // MAIR0: idx0=NC(0x44), idx1=WB(0xFF)
        smmu.w32(cbOff + 0x03cu, 0u);          // MAIR1
        const uint64_t ttbr0 = ((uint64_t)asid << 48) | (l1.pa & 0x0000ffffffffffffULL);
        smmu.w32(cbOff + 0x020u, (uint32_t)ttbr0);
        smmu.w32(cbOff + 0x024u, (uint32_t)(ttbr0 >> 32));
        smmu.w32(cbOff + 0x028u, 0u);
        smmu.w32(cbOff + 0x02cu, 0u);
        // 4. TLB invalidate + sync
        smmu.w32(cbOff + 0x618u, 0xffffffffu); // TLBIALL
        smmu.w32(cbOff + 0x7f0u, 0u);          // TLBSYNC
        for (int i = 0; i < 1000; ++i) {
            if ((smmu.r32(cbOff + 0x7f4u) & 1u) == 0u) break;
            IODelay(1);
        }
        // 5. Enable CB2 translation (M | TRE | AFE | CFRE; faults are polled)
        smmu.w32(cbOff + 0x000u, 0x00000027u);
        // 6. Route SID 5 (GMU) -> CB2 via SMR[1] / S2CR[1]
        smmu.w32(0xc00u + 4u * slot, 0x00000300u | cb);               // S2CR: TRANS | NSH | CB2
        smmu.w32(0x800u + 4u * slot, (1u << 31) | NX819J_GPU_SID_GMU); // SMR: VALID | SID=5

        const uint32_t sctlrRb = smmu.r32(cbOff + 0x000u);
        const uint32_t smrRb = smmu.r32(0x800u + 4u * slot);
        const uint32_t s2crRb = smmu.r32(0xc00u + 4u * slot);
        char buf[192];
        snprintf(buf, sizeof(buf),
                 "[nx-gpu] smmu-cb2: l1=%llx sctlr=%08x smr1=%08x s2cr1=%08x fsr=%08x\n",
                 (unsigned long long)l1.pa, sctlrRb, smrRb, s2crRb, smmu.r32(cbOff + 0x058u));
        gpuLog(buf);
        return (sctlrRb & 1u) != 0u && (smrRb & (1u << 31)) != 0u;
    }

    bool programSmmuCb0(const GpuWin &smmu, uint32_t idr1) {
        const uint32_t globalPages = 2u << ((idr1 >> 28) & 7u);
        const uint32_t cb = 0u;   // CB0 for GPU user + LPAC (SID 0 & SID 1)
        const uint32_t asid = 1u; // GPU ASID 1
        const uint32_t cbOff = (globalPages + cb) * 0x1000u;

        smmu.w32(cbOff + 0x000u, 0u);          // SCTLR = 0
        smmu.w32(cbOff + 0x058u, 0xc00001feu); // FSR clear
        smmu.w32(0x1000u + 0x800u + 4u * cb, 1u); // CBA2R: VA64
        smmu.w32(0x1000u + 4u * cb, 0x0001f300u); // CBAR: S1_TRANS_S2_BYPASS | WB | NSH
        smmu.w32(cbOff + 0x004u, 0x00000303u);    // ACTLR
        smmu.w32(cbOff + 0x010u, 0x00038011u);    // TCR2: PASIZE=36, AS=16b, SEP=UPSTREAM
        smmu.w32(cbOff + 0x030u, 0x80803520u);    // TCR: T0SZ=32, WBWA, IS, TG0=4K, EPD1=1, TG1=4K
        smmu.w32(cbOff + 0x038u, 0x0000ff44u);    // MAIR0: idx0=NC(0x44), idx1=WB(0xFF)
        smmu.w32(cbOff + 0x03cu, 0u);
        const uint64_t ttbr0 = ((uint64_t)asid << 48) | (l1.pa & 0x0000ffffffffffffULL);
        smmu.w32(cbOff + 0x020u, (uint32_t)ttbr0);
        smmu.w32(cbOff + 0x024u, (uint32_t)(ttbr0 >> 32));
        smmu.w32(cbOff + 0x028u, 0u);
        smmu.w32(cbOff + 0x02cu, 0u);
        smmu.w32(cbOff + 0x618u, 0xffffffffu); // TLBIALL
        smmu.w32(cbOff + 0x7f0u, 0u);          // TLBSYNC
        for (int i = 0; i < 1000; ++i) {
            if ((smmu.r32(cbOff + 0x7f4u) & 1u) == 0u) break;
            IODelay(1);
        }
        smmu.w32(cbOff + 0x000u, 0x00000027u); // SCTLR: M | TRE | AFE | CFRE

        // Route SID 0 (gfx3d_user) on slot 0 AND SID 1 (gfx3d_lpac) on slot 3 -> CB0 (slot 2 reserved for TZ!)
        smmu.w32(0xc00u + 4u * 0u, 0x00000300u | cb);
        smmu.w32(0x800u + 4u * 0u, (1u << 31) | NX819J_GPU_SID_USER);
        smmu.w32(0xc00u + 4u * 3u, 0x00000300u | cb);
        smmu.w32(0x800u + 4u * 3u, (1u << 31) | NX819J_GPU_SID_LPAC);

        const uint32_t sctlrRb = smmu.r32(cbOff + 0x000u);
        const uint32_t smr0Rb = smmu.r32(0x800u + 4u * 0u);
        const uint32_t smr3Rb = smmu.r32(0x800u + 4u * 3u);
        char buf[192];
        snprintf(buf, sizeof(buf),
                 "[nx-gpu] smmu-cb0: l1=%llx sctlr=%08x smr0=%08x smr3=%08x fsr=%08x\n",
                 (unsigned long long)l1.pa, sctlrRb, smr0Rb, smr3Rb, smmu.r32(cbOff + 0x058u));
        gpuLog(buf);
        return (sctlrRb & 1u) != 0u && (smr0Rb & (1u << 31)) != 0u && (smr3Rb & (1u << 31)) != 0u;
    }
};

static uint32_t rdLe32(const volatile uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// Keep GMU + GPU CB0 allocations alive for the life of the kernel once Stage-4A-3/5 starts.
static GmuCb2Space gGmuCb2, gGpuCb0;
static ContigBuf gGmuPersist, gGmuLogBuf, gGmuHfiBuf;
static ContigBuf gGmuDdrBufs[8];
static unsigned gGmuDdrCount = 0;
static ContigBuf gGpuSqeBuf, gGpuAqeBuf, gGpuRingBuf, gGpuMemptrsBuf, gGpuPwrupBuf;

static bool gpuFwMagicMatch(const volatile char *m) {
    const char *want = NX819J_GPUFW_MAGIC_STR;
    for (unsigned i = 0; i < 15u; ++i) {
        if (m[i] != want[i]) return false;
    }
    return m[15] == '\0';
}

// --- Stage-4A-4 helpers: SCM GPU_INIT_REGS, cmd-db ARC/BCM parser, Gen8 HFI transport & M1..M9 + OOB_GPU ---
struct ArcLevels {
    uint32_t addr = 0;
    uint16_t vlvl[16] = {};
    uint32_t count = 0;
};

struct BcmInfo {
    uint32_t addr = 0;
    uint32_t unit = 0;
    uint16_t width = 0;
    uint8_t vcd = 0;
    bool ok = false;
};

bool loadArcLevels(const char *name, ArcLevels *out) {
    uint8_t aux[32] = {};
    uint32_t auxLen = 0;
    if (nx819j_cmddb_find(name, &out->addr, nullptr, aux, sizeof(aux), &auxLen) != 0) return false;
    out->count = 0;
    for (uint32_t i = 0; i + 1u < auxLen && i < 32u && out->count < 16u; i += 2u) {
        uint16_t v = (uint16_t)(aux[i] | ((uint16_t)aux[i + 1u] << 8));
        if (i > 0u && v == 0u) break;
        out->vlvl[out->count++] = v;
    }
    return out->count > 0u;
}

bool loadBcmInfo(const char *name, BcmInfo *out) {
    uint8_t aux[16] = {};
    uint32_t auxLen = 0;
    if (nx819j_cmddb_find(name, &out->addr, nullptr, aux, sizeof(aux), &auxLen) != 0) return false;
    out->unit = (auxLen >= 4u) ? (uint32_t)(aux[0] | (aux[1] << 8) | (aux[2] << 16) | (aux[3] << 24)) : 0u;
    out->width = (auxLen >= 6u) ? (uint16_t)(aux[4] | (aux[5] << 8)) : 0u;
    out->vcd = (auxLen >= 7u) ? aux[6] : 0u;
    out->ok = true;
    return true;
}

static uint32_t encodeArcVote(const ArcLevels &pri, const ArcLevels &sec, uint32_t targetVlvl) {
    uint32_t k = 0;
    while (k + 1u < pri.count && pri.vlvl[k] < targetVlvl) ++k;
    const uint32_t cur = pri.vlvl[k];
    uint32_t j = 0;
    while (j + 1u < sec.count && sec.vlvl[j] < cur) ++j;
    return ((cur & 0xffffu) << 16) | ((j & 0xffu) << 8) | (k & 0xffu);
}

static uint32_t encodeDepVote(const ArcLevels &mx, uint32_t targetVlvl) {
    uint32_t j = 0;
    while (j + 1u < mx.count && mx.vlvl[j] < targetVlvl) ++j;
    return 0xffffc000u | ((j & 0x3fu) << 8) | 0xffu;
}

static uint32_t bcmTcsCmd(uint32_t commit, uint32_t valid, uint32_t x, uint32_t y) {
    return ((commit & 1u) << 30) | ((valid & 1u) << 29) | ((x & 0x3fffu) << 14) | (y & 0x3fffu);
}

static void rawSmc8(uint64_t r[8]) {
    register uint64_t x0 __asm__("x0") = r[0];
    register uint64_t x1 __asm__("x1") = r[1];
    register uint64_t x2 __asm__("x2") = r[2];
    register uint64_t x3 __asm__("x3") = r[3];
    register uint64_t x4 __asm__("x4") = r[4];
    register uint64_t x5 __asm__("x5") = r[5];
    register uint64_t x6 __asm__("x6") = r[6];
    register uint64_t x7 __asm__("x7") = r[7];
    __asm__ volatile("smc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                     :
                     : "memory");
    r[0] = x0; r[1] = x1; r[2] = x2; r[3] = x3;
    r[4] = x4; r[5] = x5; r[6] = x6; r[7] = x7;
}

int64_t scmCall(uint32_t fid, uint32_t arginfo, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                uint64_t *outX1, uint32_t *outCalls) {
    uint32_t calls = 0;
    if (outX1) *outX1 = 0;
    for (int busyTry = 0; busyTry < 5; ++busyTry) {
        uint64_t cur[8] = {fid, arginfo, a0, a1, a2, a3, 0, 0};
        for (int iter = 0; iter < 128; ++iter) {
            uint64_t regs[8];
            for (int i = 0; i < 8; ++i) regs[i] = cur[i];
            rawSmc8(regs);
            ++calls;
            const int64_t x0 = (int64_t)regs[0];
            if (x0 == 1) { // INTERRUPTED
                cur[0] = 1ULL;
                cur[6] = regs[6];
                continue;
            }
            if (x0 == 2) { // WAITQ_SLEEP
                const uint32_t callCtx = (uint32_t)regs[2];
                for (int w = 0; w < 200; ++w) {
                    uint64_t wq[8] = {0xc2002403ULL, 0, 0, 0, 0, 0, 0, 0};
                    rawSmc8(wq);
                    ++calls;
                    if (wq[0] == 0ULL) break;
                    IODelay(1000);
                }
                cur[0] = 0x42002402ULL; // WAITQ_RESUME
                cur[1] = 1ULL;
                cur[2] = callCtx;
                cur[3] = cur[4] = cur[5] = cur[6] = cur[7] = 0;
                continue;
            }
            if (x0 == -12) { // EBUSY
                IOSleep(30);
                break;
            }
            if (outX1) *outX1 = regs[1];
            if (outCalls) *outCalls = calls;
            return x0;
        }
    }
    if (outCalls) *outCalls = calls;
    return -12;
}

int64_t scmGpuInitRegs(uint32_t reqMask, uint32_t *outCalls) {
    return scmCall(0x42002801u, 1u, (uint64_t)reqMask, 0, 0, 0, nullptr, outCalls);
}

static uint32_t hfiHdr(uint8_t id, uint8_t type, uint8_t dwords, uint16_t seq) {
    return (uint32_t)id | ((uint32_t)dwords << 8) | (((uint32_t)type & 0xfu) << 16) | (((uint32_t)seq & 0xfffu) << 20);
}

struct HfiClient {
    const GpuWin *gmu = nullptr;
    uint32_t *base = nullptr;
    uint16_t seq = 0;
    uint32_t dbgCount = 0;
    uint32_t lastDbgLen = 0;
    uint32_t lastDbg[18] = {};

    uint32_t *qhdr(uint32_t q) const { return base + 6u + q * 12u; }
    uint32_t *qring(uint32_t q) const { return base + (0x1000u + q * 0x1000u) / 4u; }

    void syncCache() const { cleanDcacheRange(base, NX819J_GMU_HFI_BYTES); }

    void drainDbgQueue() {
        uint32_t *dh = qhdr(2u);
        uint32_t *dr = qring(2u);
        while (dh[10] != dh[11]) {
            uint32_t drd = dh[10];
            const uint32_t dwr = dh[11];
            if (drd >= 1024u || dwr >= 1024u) {
                if (dwr < 1024u) dh[10] = dwr;
                syncCache();
                break;
            }
            const uint32_t first = dr[drd];
            const uint32_t sz = (first >> 8) & 0xffu;
            const uint32_t avail = (dwr + 1024u - drd) % 1024u;
            if (sz == 0u || sz > avail) {
                dh[10] = dwr;
                syncCache();
                break;
            }
            ++dbgCount;
            lastDbgLen = sz < 18u ? sz : 18u;
            for (uint32_t i = 0; i < 18u; ++i) lastDbg[i] = 0u;
            for (uint32_t i = 0; i < sz; ++i) {
                if (i < 18u) lastDbg[i] = dr[drd];
                drd = (drd + 1u) % 1024u;
            }
            drd = ((drd + 3u) & ~3u) % 1024u;
            dh[10] = drd;
            syncCache();
        }
    }

    bool sendAndWaitAck(uint8_t id, const uint32_t *payload, uint32_t payloadDwords,
                        uint32_t *outAckW2, uint32_t *outAckW3, uint32_t *outF2hErr, uint32_t *outInfo) {
        if (outAckW2) *outAckW2 = 0xffffffffu;
        if (outAckW3) *outAckW3 = 0xffffffffu;
        if (outF2hErr) *outF2hErr = 0u;
        if (outInfo) *outInfo = 0u;

        syncCache();
        uint32_t *ch = qhdr(0u);
        uint32_t *cr = qring(0u);
        uint32_t wr = ch[11];
        const uint32_t rd = ch[10];
        const uint32_t total = payloadDwords + 1u;
        const uint32_t aligned = (total + 3u) & ~3u;
        if (wr >= 1024u || rd >= 1024u || (wr & 3u) != 0u) return false;
        if (((rd + 1024u - wr - 1u) % 1024u) < aligned) return false;

        seq = (uint16_t)((seq + 1u) & 0xfffu);
        if (seq == 0u) seq = 1u;
        const uint32_t hdr = hfiHdr(id, 0u, (uint8_t)total, seq);
        cr[wr] = hdr;
        wr = (wr + 1u) % 1024u;
        for (uint32_t i = 0; i < payloadDwords; ++i) {
            cr[wr] = payload[i];
            wr = (wr + 1u) % 1024u;
        }
        for (uint32_t i = total; i < aligned; ++i) {
            cr[wr] = 0xfafafafau;
            wr = (wr + 1u) % 1024u;
        }
        syncCache();
        ch[11] = wr; // WRITE_INDEX
        syncCache();
        gmu->w32(NX819J_GMU_H2G_INTR_SET, 1u); // HFI doorbell

        const uint64_t t0 = nowUs();
        while ((nowUs() - t0) < 1000000ull) {
            const uint32_t info = gmu->r32(NX819J_GMU_G2H_INTR_INFO);
            if (outInfo) *outInfo = info;
            if (info & (1u << 15)) return false; // CM3 fault
            const uint32_t clr = info & ((1u << 0) | (1u << 2));
            if (clr) gmu->w32(NX819J_GMU_G2H_INTR_CLR, clr);

            syncCache();
            uint32_t *mh = qhdr(1u);
            uint32_t *mr = qring(1u);
            while (mh[10] != mh[11]) {
                uint32_t mrd = mh[10];
                const uint32_t mwr = mh[11];
                if (mrd >= 1024u || mwr >= 1024u) return false;
                const uint32_t first = mr[mrd];
                const uint32_t sz = (first >> 8) & 0xffu;
                const uint32_t avail = (mwr + 1024u - mrd) % 1024u;
                if (sz == 0u || sz > avail) return false;
                uint32_t words[32] = {};
                for (uint32_t i = 0; i < sz; ++i) {
                    if (i < 32u) words[i] = mr[mrd];
                    mrd = (mrd + 1u) % 1024u;
                }
                mrd = ((mrd + 3u) & ~3u) % 1024u;
                mh[10] = mrd;
                syncCache();

                const uint32_t mtype = (first >> 16) & 0xfu;
                const uint32_t mid = first & 0xffu;
                if (mtype == 1u && sz >= 2u && ((words[1] & ~(1u << 19)) == (hdr & ~(1u << 19)))) {
                    if (outAckW2) *outAckW2 = (sz > 2u) ? words[2] : 0u;
                    if (outAckW3) *outAckW3 = (sz > 3u) ? words[3] : 0u;
                    drainDbgQueue();
                    return true;
                }
                if (mtype == 0u && mid == 100u) { // F2H_ERR
                    if (outF2hErr) *outF2hErr = (sz > 1u) ? words[1] : first;
                    drainDbgQueue();
                    return false;
                }
            }
            drainDbgQueue();
            if (gmu->r32(NX819J_GMU_FW_INIT_RESULT) & 0xe00u) return false;
            IODelay(200);
        }
        syncCache();
        drainDbgQueue();
        return false;
    }
};

// --- System Host DDR/CN0 Boost (RPMh DRV-2) & SM8975 Oryon CPU SCMI PERF Boost (pdp-scmi) ---
bool voteHostDdrAndCn0(uint32_t kbps, int *outCn0Rc, int *outDdrRc) {
    BcmInfo sh0, mc0, acv, cn0;
    if (outCn0Rc) *outCn0Rc = -19;
    if (outDdrRc) *outDdrRc = -19;
    if (!loadBcmInfo("CN0", &cn0) || !loadBcmInfo("SH0", &sh0) ||
        !loadBcmInfo("MC0", &mc0) || !loadBcmInfo("ACV", &acv)) {
        return false;
    }
    const Nx819jRpmhCmd cn0Cmd = {cn0.addr, 0x60000001u};
    Nx819jRpmhResult res = {};
    const int cn0Rc = nx819j_rpmh_send_active(&cn0Cmd, 1u, 1u, &res);
    if (outCn0Rc) *outCn0Rc = cn0Rc;

    // Host DDR vote (Sm8750RpmhHostDdr): x = y = peak * 1000 / unit, ACV = BIT(0) (HLOS enable)
    const uint32_t c0 = (sh0.vcd != mc0.vcd) ? 1u : 0u;
    const uint32_t c1 = (mc0.vcd != acv.vcd) ? 1u : 0u;
    const uint32_t c2 = 1u;
    const uint32_t waitMask = (c0 << 0) | (c1 << 1) | (c2 << 2);

    uint64_t shVote = (sh0.unit ? (((uint64_t)kbps * sh0.width / 16ULL) * 1000ULL / sh0.unit) : 1ULL);
    if (shVote == 0ULL) shVote = 1ULL;
    if (shVote > 0x3fffULL) shVote = 0x3fffULL;

    uint64_t mcVote = (mc0.unit ? (((uint64_t)kbps * mc0.width / 4ULL) * 1000ULL / mc0.unit) : 1ULL);
    if (mcVote == 0ULL) mcVote = 1ULL;
    if (mcVote > 0x3fffULL) mcVote = 0x3fffULL;

    const Nx819jRpmhCmd ddrCmds[3] = {
        {sh0.addr, bcmTcsCmd(c0, 1u, (uint32_t)shVote, (uint32_t)shVote)},
        {mc0.addr, bcmTcsCmd(c1, 1u, (uint32_t)mcVote, (uint32_t)mcVote)},
        {acv.addr, bcmTcsCmd(c2, 1u, 0u, 1u)}, // ACV HLOS_ENABLE = BIT(0)
    };
    const int ddrRc = nx819j_rpmh_send_active(ddrCmds, 3u, waitMask, &res);
    if (outDdrRc) *outDdrRc = ddrRc;
    return cn0Rc == 0 && ddrRc == 0;
}

struct NxPerfDom {
    uint32_t id;
    uint32_t idleLvl;
    uint32_t touchLvl;
};
static NxPerfDom gPerfDom[6];
static uint32_t gPerfDomN;
static GpuWin gPerfTx;
static GpuWin gPerfSram;
static uint32_t gPerfSeq;
static int gPerfBoosted;

static int32_t perfSetLevel(uint32_t dom, uint32_t level) {
    if (!gPerfTx.base || !gPerfSram.base) return -19;
    constexpr uint64_t kShmemOff = 0x80ULL;
    constexpr uint64_t kDoorbell = 0x104ULL;
    const uint64_t tWait = nowUs();
    while ((gPerfSram.r32(kShmemOff + 0x04ULL) & 1u) == 0u) {
        if ((nowUs() - tWait) > 8000ull) return -110;
        spinUs(20);
    }
    gPerfSeq = (gPerfSeq + 1u) ? (gPerfSeq + 1u) : 1u;
    const uint32_t tok = gPerfSeq & 0x3ffu;
    const uint32_t hdr = (0x7u & 0xffu) | ((0x13u & 0xffu) << 10) | (tok << 18);
    gPerfSram.w32(kShmemOff + 0x04ULL, 0u);
    gPerfSram.w32(kShmemOff + 0x10ULL, 0u);
    gPerfSram.w32(kShmemOff + 0x14ULL, 12u);
    gPerfSram.w32(kShmemOff + 0x18ULL, hdr);
    gPerfSram.w32(kShmemOff + 0x1cULL, dom);
    gPerfSram.w32(kShmemOff + 0x20ULL, level);
    gPerfTx.w32(kDoorbell, gPerfSeq);
    const uint64_t t0 = nowUs();
    for (;;) {
        const uint32_t st = gPerfSram.r32(kShmemOff + 0x04ULL);
        if ((st & 3u) && (((gPerfSram.r32(kShmemOff + 0x18ULL) >> 18) & 0x3ffu) == tok)) {
            if (st & 2u) return -5;
            return (int32_t)gPerfSram.r32(kShmemOff + 0x1cULL);
        }
        if ((nowUs() - t0) > 8000ull) return -111;
        spinUs(20);
    }
}

// One table step above the cool idle level, and only while a finger or key is down.
// The idle level stays the 45% boot choice. This does not re-enumerate SCMI.
extern "C" void nx819j_perf_interactive(int active) {
    if (gPerfDomN == 0u || !gPerfTx.base) return;
    if ((active != 0) == (gPerfBoosted != 0)) return;
    int32_t rc = 0;
    for (uint32_t i = 0; i < gPerfDomN; ++i) {
        const uint32_t lvl = active ? gPerfDom[i].touchLvl : gPerfDom[i].idleLvl;
        const int32_t one = perfSetLevel(gPerfDom[i].id, lvl);
        if (one != 0) rc = one;
    }
    gPerfBoosted = active ? 1 : 0;
    char buf[96];
    snprintf(buf, sizeof(buf), "[nx-perf] interactive=%d rc=%d dom=%u\n", gPerfBoosted, rc, gPerfDomN);
    gpuLog(buf);
}

void boostOryonCpuScmi() {
    // Verified directly from SM8975 vendor_boot_a.img DTB[0]:
    //   /soc/qcom,pdp-scmi (protocol@13 PERF, referenced by all 8 Oryon /cpus/cpu@* clocks):
    //   mboxes = <&pdp0 (0x19990000) chan 0> -> doorbell = 0x19990000 + 0x100 + 8*0 + 4 = 0x19990104
    //   shmem  = pdp-sram@81f08000/scmi-shmem@80 -> PA 0x81f08080, size 0x80 (128 B)
    // Conservative cool default (45% -> ~1.9-2.1 GHz) until dynamic governor + TSENS loop is wired!
    // Never pin Oryon at 85% statically (overheats under sustained software rendering).
    uint32_t targetPct = 45u;
    (void)PE_parse_boot_argn("nx-cpufreq", &targetPct, sizeof(targetPct));
    if (targetPct == 0u) return;
    if (targetPct > 100u) targetPct = 100u;

    if (!gPerfTx.open(0x19990000ULL, 0x1000ULL) || !gPerfSram.open(0x81f08000ULL, 0x1000ULL)) {
        gpuLog("[nx-perf] pdp-scmi map failed\n");
        return;
    }
    constexpr uint64_t kShmemOff = 0x80ULL;
    constexpr uint64_t kDoorbell = 0x104ULL;
    uint32_t seq = 0;

    auto scmiXfer = [&](uint32_t proto, uint32_t msg, const uint32_t *tx, uint32_t txW,
                        uint32_t *rx, uint32_t rxMaxW, uint32_t *outBytes) -> int32_t {
        if (outBytes) *outBytes = 0;
        const uint64_t tWait = nowUs();
        while ((gPerfSram.r32(kShmemOff + 0x04ULL) & 1u) == 0u) {
            if ((nowUs() - tWait) > 30000ull) return -110;
            IODelay(20);
        }
        seq = (seq + 1u) ? (seq + 1u) : 1u;
        const uint32_t tok = seq & 0x3ffu;
        const uint32_t hdr = (msg & 0xffu) | ((proto & 0xffu) << 10) | (tok << 18);
        gPerfSram.w32(kShmemOff + 0x04ULL, 0u);             // channel_status = busy
        gPerfSram.w32(kShmemOff + 0x10ULL, 0u);             // flags = polled
        gPerfSram.w32(kShmemOff + 0x14ULL, 4u + 4u * txW);  // length
        gPerfSram.w32(kShmemOff + 0x18ULL, hdr);
        for (uint32_t i = 0; i < txW; ++i) {
            gPerfSram.w32(kShmemOff + 0x1cULL + 4u * i, tx[i]);
        }
        gPerfTx.w32(kDoorbell, seq);

        const uint64_t t0 = nowUs();
        uint32_t st = 0;
        for (;;) {
            st = gPerfSram.r32(kShmemOff + 0x04ULL);
            if ((st & 3u) && (((gPerfSram.r32(kShmemOff + 0x18ULL) >> 18) & 0x3ffu) == tok)) break;
            if ((nowUs() - t0) > 30000ull) return -111;
            IODelay(20);
        }
        if (st & 2u) return -5;
        const uint32_t len = gPerfSram.r32(kShmemOff + 0x14ULL);
        if (len < 8u || len > 0x68u) return -22;
        const int32_t code = (int32_t)gPerfSram.r32(kShmemOff + 0x1cULL);
        if (code != 0) return code;
        const uint32_t bytes = len - 8u;
        if (outBytes) *outBytes = bytes;
        const uint32_t words = ((bytes + 3u) / 4u < rxMaxW) ? ((bytes + 3u) / 4u) : rxMaxW;
        for (uint32_t i = 0; i < words; ++i) {
            rx[i] = gPerfSram.r32(kShmemOff + 0x20ULL + 4u * i);
        }
        return 0;
    };

    uint32_t rx[24] = {}, rbytes = 0;
    uint32_t perfVer = 0, numDom = 0;
    const int32_t vrc = scmiXfer(0x13u, 0x0u, nullptr, 0u, rx, 2u, &rbytes);
    if (vrc == 0) perfVer = rx[0];
    const int32_t arc = (vrc == 0) ? scmiXfer(0x13u, 0x1u, nullptr, 0u, rx, 4u, &rbytes) : vrc;
    if (arc == 0) numDom = rx[0] & 0xffffu;

    char buf[256];
    if (arc != 0 || numDom == 0u) {
        snprintf(buf, sizeof(buf), "[nx-perf] pdp-scmi probe failed: vrc=%d arc=%d ver=%08x dom=%u\n",
                 vrc, arc, perfVer, numDom);
        gpuLog(buf);
        return;
    }

    const bool v4 = ((perfVer >> 16) >= 4u);
    const uint32_t entryW = v4 ? 5u : 3u;
    size_t pos = (size_t)snprintf(buf, sizeof(buf), "[nx-perf] pdp-scmi ver=%08x dom=%u pct=%u%%:",
                                  perfVer, numDom, targetPct);

    for (uint32_t d = 0; d < numDom && d < 6u; ++d) {
        uint32_t dRx[8] = {}, dBytes = 0;
        if (scmiXfer(0x13u, 0x3u, &d, 1u, dRx, 8u, &dBytes) != 0 || dBytes < 16u) continue;
        const uint32_t flags = dRx[0];
        const uint32_t sustKhz = dRx[2];
        const uint32_t sustPerf = dRx[3];
        const bool indexing = v4 && ((flags & (1u << 25)) != 0u);

        uint32_t curLvl = 0;
        (void)scmiXfer(0x13u, 0x8u, &d, 1u, &curLvl, 1u, &dBytes);

        // Enumerate ALL performance levels (pdp-sram is 128 B -> 4 v4 entries per round; up to 64 levels!)
        uint32_t lvlVal[64] = {};
        uint32_t lvlKhz[64] = {};
        uint32_t cnt = 0;
        for (uint32_t round = 0; round < 64u && cnt < 64u; ++round) {
            const uint32_t req[2] = {d, cnt};
            uint32_t lRx[24] = {}, lBytes = 0;
            if (scmiXfer(0x13u, 0x4u, req, 2u, lRx, 24u, &lBytes) != 0 || lBytes < 4u) break;
            const uint32_t ret = lRx[0] & 0xfffu;
            const uint32_t rem = (lRx[0] >> 16) & 0xffffu;
            if (ret == 0u) break;
            for (uint32_t i = 0; i < ret && cnt < 64u; ++i) {
                const uint32_t baseW = 1u + i * entryW;
                if (baseW + entryW > 24u) break;
                const uint32_t perf = lRx[baseW + 0u];
                const uint32_t indKhz = v4 ? lRx[baseW + 3u] : 0u;
                const uint32_t idx = v4 ? lRx[baseW + 4u] : cnt;
                lvlVal[cnt] = indexing ? idx : perf;
                if (indKhz) {
                    lvlKhz[cnt] = indKhz;
                } else if (sustKhz && sustPerf) {
                    lvlKhz[cnt] = (uint32_t)(((uint64_t)perf * sustKhz) / sustPerf);
                } else {
                    lvlKhz[cnt] = perf;
                }
                ++cnt;
            }
            if (rem == 0u) break;
        }

        uint32_t curKhz = 0;
        for (uint32_t i = 0; i < cnt; ++i) {
            if (lvlVal[i] == curLvl) { curKhz = lvlKhz[i]; break; }
        }
        uint32_t setTarget = curLvl;
        uint32_t setKhz = curKhz, maxKhz = (cnt ? lvlKhz[cnt - 1u] : 0u);
        int32_t setRc = 0;
        uint32_t postLvl = curLvl;
        if (cnt > 0u && (flags & (1u << 30))) {
            uint32_t pick = (cnt - 1u) * targetPct / 100u;
            if (pick >= cnt) pick = cnt - 1u;
            // Compare actual frequency in kHz (not opaque v4 level value!) and never downclock below UEFI boot freq.
            if (lvlKhz[pick] > curKhz) {
                setTarget = lvlVal[pick];
                setKhz = lvlKhz[pick];
                const uint32_t setReq[2] = {d, setTarget};
                setRc = scmiXfer(0x13u, 0x7u, setReq, 2u, rx, 1u, &dBytes);
                (void)scmiXfer(0x13u, 0x8u, &d, 1u, &postLvl, 1u, &dBytes);
            }
        }
        uint32_t postKhz = setKhz;
        for (uint32_t i = 0; i < cnt; ++i) {
            if (lvlVal[i] == postLvl) { postKhz = lvlKhz[i]; break; }
        }
        if (gPerfDomN < 6u && cnt > 0u) {
            uint32_t up = 0;
            for (uint32_t i = 0; i < cnt; ++i) {
                if (lvlVal[i] == postLvl) { up = i; break; }
            }
            const uint32_t cap = (cnt - 1u) * 60u / 100u;
            if (up < cap && up + 1u < cnt) up += 1u;
            gPerfDom[gPerfDomN].id = d;
            gPerfDom[gPerfDomN].idleLvl = postLvl;
            gPerfDom[gPerfDomN].touchLvl = lvlVal[up];
            gPerfDomN++;
        }
        int n = snprintf(buf + pos, sizeof(buf) - pos, " d%u(%u:%u->%u/%uMHz,l=%u->%u,rc=%d)",
                         d, cnt, curKhz / 1000u, postKhz / 1000u, maxKhz / 1000u, curLvl, postLvl, setRc);
        if (n > 0 && pos + (size_t)n < sizeof(buf) - 2u) pos += (size_t)n;
    }
    snprintf(buf + pos, sizeof(buf) - pos, "\n");
    gpuLog(buf);
    gPerfSeq = seq;
}

bool runStage4a4HfiAndGxOn(const GpuWin &gmu, const GpuWin &rscc, const GpuWin &gxclk,
                           const GpuWin &kgsl, const GpuWin &cxMisc) {
    char buf[256];
    ArcLevels gfx, gmxc, cx, mx;
    BcmInfo sh0, mc0, acv, cn0;
    if (!loadArcLevels("gfx.lvl", &gfx) || !loadArcLevels("cx.lvl", &cx) || !loadArcLevels("mx.lvl", &mx) ||
        !loadBcmInfo("SH0", &sh0) || !loadBcmInfo("MC0", &mc0) || !loadBcmInfo("ACV", &acv) || !loadBcmInfo("CN0", &cn0)) {
        gpuLog("[nx-gpu] Stage-4A-4 FAIL: missing cmd-db ARC/BCM resources\n");
        return false;
    }
    const bool hasGmxc = loadArcLevels("gmxc.lvl", &gmxc);
    const ArcLevels &gxSec = hasGmxc ? gmxc : mx;

    // 1. Build Gen8 HFI_H2F_TABLE (id 15, HFI_TABLE_GPU_PERF=1) from SM8975 vendor_boot pwrlevels-0 (ascending)
    struct GpuOpp { uint32_t khz; uint32_t vlvl; uint8_t bus; };
    static const GpuOpp kOpps[10] = {
        {125000u, 0x31u, 1u}, // lvl 1
        {157000u, 0x32u, 1u}, // lvl 2 (initial safe vote)
        {190000u, 0x33u, 1u}, // lvl 3
        {222000u, 0x34u, 1u}, // lvl 4
        {274000u, 0x36u, 2u}, // lvl 5
        {325000u, 0x38u, 2u}, // lvl 6
        {422000u, 0x40u, 3u}, // lvl 7
        {500000u, 0x50u, 5u}, // lvl 8
        {578000u, 0x80u, 5u}, // lvl 9
        {693000u, 0xc0u, 7u}, // lvl 10
    };
    uint32_t perfPayload[64] = {};
    uint32_t pn = 0;
    perfPayload[pn++] = 0u;  // version
    perfPayload[pn++] = 1u;  // HFI_TABLE_GPU_PERF
    perfPayload[pn++] = 11u; // gx_count (off + 10 levels)
    perfPayload[pn++] = 3u;  // stride
    perfPayload[pn++] = 0u;
    perfPayload[pn++] = 0xffffffffu; // A830_DEP_VOTE_OFF
    perfPayload[pn++] = 0u;
    for (unsigned i = 0; i < 10u; ++i) {
        perfPayload[pn++] = encodeArcVote(gfx, gxSec, kOpps[i].vlvl);
        perfPayload[pn++] = encodeDepVote(mx, kOpps[i].vlvl);
        perfPayload[pn++] = kOpps[i].khz;
    }
    // CX table: off + 788 MHz (0x40) + 825 MHz (0xc0) matching gpucc-hawi.c ftbl_gpu_cc_gmu_clk_src
    perfPayload[pn++] = 3u; // cx_count
    perfPayload[pn++] = 2u; // stride
    perfPayload[pn++] = encodeArcVote(cx, mx, 0u);
    perfPayload[pn++] = 0u;
    perfPayload[pn++] = encodeArcVote(cx, mx, 0x40u);
    perfPayload[pn++] = 788000u;
    perfPayload[pn++] = encodeArcVote(cx, mx, 0xc0u);
    perfPayload[pn++] = 825000u;

    // 2. Build Gen8 HFI_H2F_BW_VOTE_TBL (id 3, 159 payload dwords -> 160 total) from SM8975 qcom,bus-table-ddr
    static const uint32_t kDdrKbps[12] = {
        0u, 2136718u, 5285156u, 6074218u, 6671875u, 8171875u,
        10687500u, 12449218u, 14398437u, 16500000u, 18671875u, 20832031u
    };
    uint32_t bwMsg[160] = {};
    const uint32_t c0 = (sh0.vcd != mc0.vcd) ? 1u : 0u;
    const uint32_t c1 = (mc0.vcd != acv.vcd) ? 1u : 0u;
    const uint32_t c2 = 1u;
    const uint32_t ddrWaitMask = (c0 << 0) | (c1 << 1) | (c2 << 2);
    bwMsg[1] = 12u; // ddr_levels
    bwMsg[2] = 1u;  // cnoc_cmds
    bwMsg[3] = 3u;  // ddr_cmds
    bwMsg[4] = 1u;  // cnoc_wait
    bwMsg[5] = ddrWaitMask;
    bwMsg[6] = cn0.addr;
    bwMsg[12] = 0x40000000u; // CN0 off (lvl 0)
    bwMsg[18] = 0x60000001u; // CN0 on  (lvl 1)
    bwMsg[24] = sh0.addr;
    bwMsg[25] = mc0.addr;
    bwMsg[26] = acv.addr;
    for (unsigned lvl = 0; lvl < 12u; ++lvl) {
        const uint32_t kbps = kDdrKbps[lvl];
        uint32_t *row = &bwMsg[32u + lvl * 8u];
        if (kbps == 0u) {
            row[0] = bcmTcsCmd(c0, 0u, 0u, 0u);
            row[1] = bcmTcsCmd(c1, 0u, 0u, 0u);
            row[2] = bcmTcsCmd(c2, 0u, 0u, 0u);
        } else {
            // annibale no-AB form: x = 0, y = ceil_or_1(peak * 1000 / unit)
            uint64_t shPeak = ((uint64_t)kbps * sh0.width) / 16ULL;
            uint64_t shVote = (sh0.unit ? (shPeak * 1000ULL / sh0.unit) : 1ULL);
            if (shVote == 0ULL) shVote = 1ULL;
            if (shVote > 0x3fffULL) shVote = 0x3fffULL;

            uint64_t mcPeak = ((uint64_t)kbps * mc0.width) / 4ULL;
            uint64_t mcVote = (mc0.unit ? (mcPeak * 1000ULL / mc0.unit) : 1ULL);
            if (mcVote == 0ULL) mcVote = 1ULL;
            if (mcVote > 0x3fffULL) mcVote = 0x3fffULL;

            const uint32_t acvBit = (kbps >= 10687500u) ? (1u << 2) : 0u;
            row[0] = bcmTcsCmd(c0, 1u, 0u, (uint32_t)shVote);
            row[1] = bcmTcsCmd(c1, 1u, 0u, (uint32_t)mcVote);
            row[2] = bcmTcsCmd(c2, 1u, 0u, acvBit);
        }
    }

    // 3. Send HFI M1 (PERF_TABLE), M2 (BW_TABLE), M5 (IFPC=0), M6 (CORE_FW_START), M8 (START), M9 (GX_BW_PERF_VOTE)
    HfiClient hfi;
    hfi.gmu = &gmu;
    hfi.base = reinterpret_cast<uint32_t *>(gGmuHfiBuf.va);

    uint32_t w2 = 0, w3 = 0, f2hErr = 0, info = 0;
    const bool m1 = hfi.sendAndWaitAck(15u, perfPayload, pn, &w2, &w3, &f2hErr, &info);
    const uint32_t m1e = w2;
    bool m2 = false, m5 = false, m6 = false, m8 = false, m9 = false;
    uint32_t m2e = 0xffu, m5v = 0xffu, m5e = 0xffu, m6e = 0xffu, m8e = 0xffu, m9e = 0xffu;

    if (m1 && m1e == 0u) {
        m2 = hfi.sendAndWaitAck(3u, &bwMsg[1], 159u, &w2, &w3, &f2hErr, &info);
        m2e = w2;
    }
    if (m2 && m2e == 0u) {
        const uint32_t ifpcOff[3] = {9u, 0u, 0u}; // FEATURE_IFPC = 9, enable = 0, hyst = 0
        m5 = hfi.sendAndWaitAck(11u, ifpcOff, 3u, &w2, &w3, &f2hErr, &info);
        m5v = w2;
        m5e = w3;
    }
    if (m5) {
        const uint32_t handle = 0u;
        m6 = hfi.sendAndWaitAck(14u, &handle, 1u, &w2, &w3, &f2hErr, &info);
        m6e = w2;
    }
    if (m6 && m6e == 0u) {
        m8 = hfi.sendAndWaitAck(10u, nullptr, 0u, &w2, &w3, &f2hErr, &info);
        m8e = w2;
    }
    if (m8 && m8e == 0u) {
        // KGSL/Gen8 design format: bw = 0xFFFF0000 (NO_AB) | bus_level
        // Default level=8 (500 MHz) + DDR bus=5 (8.17 GB/s): cool thermals & snappy UI/Metal + GPU scanout blit!
        uint32_t gpuLvl = 8u, busLvl = 5u;
        (void)PE_parse_boot_argn("nx-gpu-lvl", &gpuLvl, sizeof(gpuLvl));
        (void)PE_parse_boot_argn("nx-gpu-bus", &busLvl, sizeof(busLvl));
        if (gpuLvl < 1u) gpuLvl = 1u;
        if (gpuLvl > 10u) gpuLvl = 10u;
        if (busLvl < 1u) busLvl = 1u;
        if (busLvl > 11u) busLvl = 11u;
        const uint32_t vote[3] = {1u, gpuLvl, 0xffff0000u | busLvl};
        m9 = hfi.sendAndWaitAck(30u, vote, 3u, &w2, &w3, &f2hErr, &info);
        m9e = w2;
    }

    // 4. If HFI M1..M9 succeeded, assert OOB_GPU_SET (bit30) -> wait OOB_GPU_ACK (bit31) -> poll GX ON!
    bool oobOk = false, gxOn = false;
    uint32_t oobUs = 0, gxUs = 0;
    uint32_t gfxPwr = gmu.r32(NX819J_GMU_GFX_PWR_CLK_STS);
    uint32_t rpmhSt = gmu.r32(NX819J_GMU_RPMH_PWR_STATE);
    uint32_t cxGfxSt = cxMisc.r32(NX819J_CX_MISC_GFX_PWR_STS);
    uint32_t gxGdsc = gxclk.base ? gxclk.r32(NX819J_GXCLKCTL_GX_GDSCR) : 0u;
    uint32_t rbbmSt = 0xdeadbeefu, rbbmSt1 = 0xdeadbeefu;

    if (m9 && m9e == 0u) {
        if (gmu.r32(NX819J_GMU_G2H_INTR_INFO) & (1u << 31)) {
            gmu.w32(NX819J_GMU_G2H_INTR_CLR, 1u << 31);
        }
        const uint64_t to0 = nowUs();
        gmu.w32(NX819J_GMU_H2G_INTR_SET, 1u << 30); // OOB_GPU_SET
        while ((nowUs() - to0) < 200000ull) {
            if (gmu.r32(NX819J_GMU_G2H_INTR_INFO) & (1u << 31)) {
                oobOk = true;
                break;
            }
            IODelay(100);
        }
        oobUs = (uint32_t)(nowUs() - to0);
        gmu.w32(NX819J_GMU_G2H_INTR_CLR, 1u << 31);

        if (oobOk) {
            const uint64_t tg0 = nowUs();
            while ((nowUs() - tg0) < 200000ull) {
                gfxPwr = gmu.r32(NX819J_GMU_GFX_PWR_CLK_STS);
                if ((gfxPwr & 0x3u) == 0u) {
                    gxOn = true;
                    break;
                }
                IODelay(100);
            }
            gxUs = (uint32_t)(nowUs() - tg0);
            rpmhSt = gmu.r32(NX819J_GMU_RPMH_PWR_STATE);
            cxGfxSt = cxMisc.r32(NX819J_CX_MISC_GFX_PWR_STS);
            gxGdsc = gxclk.base ? gxclk.r32(NX819J_GXCLKCTL_GX_GDSCR) : 0u;
            if (gxOn) {
                rbbmSt = kgsl.r32(NX819J_RBBM_STATUS);
                rbbmSt1 = kgsl.r32(NX819J_RBBM_STATUS1);
            }
        }
    }

    snprintf(buf, sizeof(buf),
             "[nx-gpu] Stage-4A-4 HFI: m1=%d(%x) m2=%d(%x) m5=%d(%x/%x) m6=%d(%x) m8=%d(%x) m9=%d(%x) "
             "f2h=%x info=%08x ao=%08x rsc=%08x/%08x\n",
             m1, m1e, m2, m2e, m5, m5v, m5e, m6, m6e, m8, m8e, m9, m9e, f2hErr, info,
             gmu.r32(NX819J_GMU_AO_HOST_INTR_STS), rscc.r32(NX819J_RSCC_STATUS0_DRV0),
             rscc.r32(NX819J_RSCC_SEQ_BUSY_DRV0));
    gpuLog(buf);
    uint32_t gxPll0 = gxclk.base ? gxclk.r32(0x0000u) : 0u;
    uint32_t gxOp = gxclk.base ? gxclk.r32(0x0004u) : 0u;
    uint32_t gxL = gxclk.base ? gxclk.r32(0x0010u) : 0u;
    if (hfi.dbgCount > 0u) {
        char asc[68] = {};
        size_t ap = 0;
        for (uint32_t w = 2u; w < hfi.lastDbgLen && w < 18u && ap + 4u < sizeof(asc); ++w) {
            uint32_t v = hfi.lastDbg[w];
            for (unsigned b = 0; b < 4u; ++b) {
                char c = (char)((v >> (b * 8u)) & 0xffu);
                asc[ap++] = (c >= 32 && c <= 126) ? c : '.';
            }
        }
        asc[ap] = '\0';
        snprintf(buf, sizeof(buf),
                 "[nx-gpu] Stage-4A-4 DBGQ(n=%u,sz=%u): hdr=%08x code=%08x '%s'\n",
                 hfi.dbgCount, hfi.lastDbgLen, hfi.lastDbg[0], hfi.lastDbg[1], asc);
        gpuLog(buf);

        // Dump GMU log ring (gGmuLogBuf @ 0x60004000) around GENERAL_9 wptr + GXCLKCTL PLL/GDSCR!
        // HAL_clk_ValidateRegTimeout logs the exact failing 0x440xxxxx register address right before timeout!
        cleanDcacheRange(gGmuLogBuf.va, NX819J_GMU_LOG_BYTES);
        const uint32_t logWptr = gmu.r32(NX819J_GMU_GENERAL_9);
        const uint32_t *lw = reinterpret_cast<const uint32_t *>(gGmuLogBuf.va);
        const uint32_t maxW = NX819J_GMU_LOG_BYTES / 4u;
        uint32_t mmioHits[8] = {};
        unsigned nHits = 0;
        for (uint32_t i = 0; i < maxW; ++i) {
            uint32_t v = lw[i];
            if ((v & 0xfff00000u) == 0x44000000u) {
                if (nHits < 8u) {
                    mmioHits[nHits++] = v;
                } else {
                    for (unsigned k = 0; k < 7u; ++k) mmioHits[k] = mmioHits[k + 1u];
                    mmioHits[7] = v;
                }
            }
        }
        snprintf(buf, sizeof(buf),
                 "[nx-gpu] GMU-LOG wptr=%u gxpll=%08x/%08x/%08x mmio(%u)=%08x %08x %08x %08x %08x %08x %08x %08x\n",
                 logWptr, gxPll0, gxOp, gxL, nHits,
                 mmioHits[0], mmioHits[1], mmioHits[2], mmioHits[3],
                 mmioHits[4], mmioHits[5], mmioHits[6], mmioHits[7]);
        gpuLog(buf);
    }
    snprintf(buf, sizeof(buf),
             "[nx-gpu] Stage-4A-4 GX: oob=%d(%uus) gx_on=%d(%uus) gfx_pwr=%08x rpmh=%08x cx_gx=%08x "
             "gx_gdsc=%08x gxpll=%08x/%08x/%08x rbbm=%08x/%08x\n",
             oobOk, oobUs, gxOn, gxUs, gfxPwr, rpmhSt, cxGfxSt, gxGdsc, gxPll0, gxOp, gxL, rbbmSt, rbbmSt1);
    gpuLog(buf);
    return m9 && m9e == 0u && oobOk && gxOn;
}

static uint32_t pm4OddParity(uint32_t x) {
    return (__builtin_popcount(x) & 1) ? 0u : 1u;
}
static uint32_t pm4Type7(uint32_t opcode, uint32_t count) {
    return (7u << 28) | ((opcode & 0x7fu) << 16) | (pm4OddParity(opcode & 0x7fu) << 23) |
           (count & 0x7fffu) | (pm4OddParity(count & 0x7fffu) << 15);
}

// Stage-4A-5 (nx-gpu>=5): SMMU CB0 (SID 0 + LPAC SID 1) + SQE/AQE + Gen8 hw_init + Ring0 CP_ME_INIT
// + ZAP PAS 13 + CP_SET_SECURE_MODE 0 + CP_MEM_WRITE / CP_EVENT_WRITE7 Fence Self-Test!
bool runStage4a5CpAndZap(const GpuWin &smmu, uint32_t smmuIdr1, const GpuWin &kgsl, const GpuWin &gmu,
                        bool useNativeRing) {
    char buf[256];
    const uint32_t sqeLen = gNx819jGpuFwSlot.hdr.sqe_len;
    const uint32_t aqeLen = gNx819jGpuFwSlot.hdr.aqe_len;
    const uint32_t zapLen = gNx819jGpuFwSlot.hdr.zap_len;
    if (sqeLen <= 4u || aqeLen <= 4u || zapLen < 64u ||
        gNx819jGpuFwSlot.hdr.sqe_off + sqeLen > NX819J_GPUFW_CAPACITY ||
        gNx819jGpuFwSlot.hdr.aqe_off + aqeLen > NX819J_GPUFW_CAPACITY ||
        gNx819jGpuFwSlot.hdr.zap_off + zapLen > NX819J_GPUFW_CAPACITY) {
        gpuLog("[nx-gpu] Stage-4A-5 FAIL: missing SQE/AQE/ZAP firmware in fw-slot\n");
        return false;
    }

    // 1. Setup SMMU CB0 (SID 0 user + SID 1 LPAC) + SCM CP_SMMU_APERTURE(0)
    constexpr uint32_t kVaSqe = 0x00100000u;
    constexpr uint32_t kVaAqe = 0x00140000u;
    constexpr uint32_t kVaRing = 0x00180000u;
    constexpr uint32_t kVaMemptrs = 0x00190000u;
    constexpr uint32_t kVaPwrup = 0x00194000u;
    constexpr uint32_t kVaIb = 0x00195000u, kVaResult = 0x00196000u;
    constexpr uint32_t kRingBytes = 0x8000u; // 32 KiB = 8192 dwords

    if (!gGpuCb0.initTables() ||
        !gGpuSqeBuf.alloc(sqeLen - 4u) || !gGpuAqeBuf.alloc(aqeLen - 4u) ||
        !gGpuRingBuf.alloc(kRingBytes) || !gGpuMemptrsBuf.alloc(0x1000u) || !gGpuPwrupBuf.alloc(0x1000u)) {
        gpuLog("[nx-gpu] Stage-4A-5 FAIL: CB0 buffer alloc failed\n");
        return false;
    }
    const volatile uint8_t *sqeSrc = &gNx819jGpuFwSlot.payload[gNx819jGpuFwSlot.hdr.sqe_off + 4u];
    for (uint32_t i = 0; i < sqeLen - 4u; ++i) gGpuSqeBuf.va[i] = sqeSrc[i];
    cleanDcacheRange(gGpuSqeBuf.va, gGpuSqeBuf.size);

    const volatile uint8_t *aqeSrc = &gNx819jGpuFwSlot.payload[gNx819jGpuFwSlot.hdr.aqe_off + 4u];
    for (uint32_t i = 0; i < aqeLen - 4u; ++i) gGpuAqeBuf.va[i] = aqeSrc[i];
    cleanDcacheRange(gGpuAqeBuf.va, gGpuAqeBuf.size);

    cleanDcacheRange(gGpuRingBuf.va, gGpuRingBuf.size);
    cleanDcacheRange(gGpuMemptrsBuf.va, gGpuMemptrsBuf.size);
    cleanDcacheRange(gGpuPwrupBuf.va, gGpuPwrupBuf.size);

    ContigBuf ib, result;
    if (useNativeRing) {
        // Normal GPU data reads fetch the IB. Only the result page is writable by the IB.
        constexpr uint64_t xn = 3ULL << 53;
        if (!ib.alloc(4096) || !result.alloc(4096) ||
            !gGpuCb0.mapRange(kVaIb, ib.pa, ib.size, xn | 0xfc3) ||
            !gGpuCb0.mapRange(kVaResult, result.pa, result.size, xn | 0xf43)) return false;
    }
    if (!gGpuCb0.mapRange(kVaSqe, gGpuSqeBuf.pa, gGpuSqeBuf.size) ||
        !gGpuCb0.mapRange(kVaAqe, gGpuAqeBuf.pa, gGpuAqeBuf.size) ||
        !gGpuCb0.mapRange(kVaRing, gGpuRingBuf.pa, gGpuRingBuf.size) ||
        !gGpuCb0.mapRange(kVaMemptrs, gGpuMemptrsBuf.pa, gGpuMemptrsBuf.size) ||
        !gGpuCb0.mapRange(kVaPwrup, gGpuPwrupBuf.pa, gGpuPwrupBuf.size) ||
        !gGpuCb0.programSmmuCb0(smmu, smmuIdr1)) {
        gpuLog("[nx-gpu] Stage-4A-5 FAIL: SMMU CB0 setup failed\n");
        return false;
    }

    uint64_t apX1 = 0;
    const int64_t apRc = scmCall(0x42000c1bu, 4u, 0xffff0000u, 0xffffffffu, 0xffffffffu, 0xffffffffu, &apX1, nullptr);

    // 2. Minimal Gen8 hw_init (matches A830Cp.cpp annibale proven sequence)
    auto gpuW = [&](uint32_t dw, uint32_t val) { kgsl.w32((uint64_t)dw * 4ULL, val); };
    auto gpuW64 = [&](uint32_t dw, uint64_t val) {
        kgsl.w32((uint64_t)dw * 4ULL, (uint32_t)val);
        kgsl.w32((uint64_t)(dw + 1u) * 4ULL, (uint32_t)(val >> 32));
    };
    auto gpuR = [&](uint32_t dw) -> uint32_t { return kgsl.r32((uint64_t)dw * 4ULL); };
    auto setPipe = [&](uint32_t pipe) { gpuW(0x0081cu, (pipe & 0xfu) << 12); };

    setPipe(0u);
    gpuW(0x03c45u, 0u); // GBIF_HALT = 0
    gpuW(0x0000au, 0u); // RBBM_GBIF_HALT = 0
    gpuW(0x00062u, 0u); // RBBM_INT_0_MASK = 0 (polled bring-up)
    gpuW(0x0019eu, 0xffffffffu);           // A8XX_RBBM_PERFCTR_GPU_BUSY_MASKED
    gpuW64(0x00f08u, 0x04000000ULL);       // A8XX_UCHE_CCHE_GC_GMEM_RANGE_MIN (64 MiB aligned)
    gpuW64(0x0ae10u, 0x04000000ULL);       // A8XX_SP_HLSQ_GC_GMEM_RANGE_MIN
    gpuW64(0x00e08u, 0x0001fffffffff000ULL); // A8XX_UCHE_TRAP_BASE (49-bit top - 4K)
    gpuW64(0x00e06u, 0x0001fffffffff000ULL); // A8XX_UCHE_WRITE_THRU_BASE
    gpuW(0x00e11u, 0x81u);                 // A8XX_UCHE_CLIENT_PF
    gpuW(0x00814u, 0x00000101u);           // A8XX_CP_SMMU_STREAM_ID_LPAC (SID 1)

    // Per-pipe APRIV & fault masks (BR=1, BV=2, AQE0=4, AQE1=5, DDE_BR=6, DDE_BV=7)
    static const uint32_t kPipes[6] = {1u, 2u, 4u, 5u, 6u, 7u};
    for (unsigned i = 0; i < 6u; ++i) {
        setPipe(kPipes[i]);
        gpuW(0x0084du, (kPipes[i] == 1u) ? 0x6fu : 0x0fu); // CP_APRIV_CNTL_PIPE
        gpuW(0x008b8u, 0x07e83f7fu);                       // CP_INTERRUPT_STATUS_MASK_PIPE
        gpuW(0x008b4u, 0x0000077fu);                       // CP_HW_FAULT_STATUS_MASK_PIPE
    }
    setPipe(0u);
    gpuW(0x008b6u, 0x007f007fu); // CP_INTERRUPT_STATUS_MASK_GLOBAL
    // Clear A8XX_RBBM_SECVID_TSB_CNTL (0x0f803), BASE (0x0f800), SIZE (0x0f802)
    gpuW(0x0f803u, 0u);
    gpuW64(0x0f800u, 0ULL);
    gpuW(0x0f802u, 0u);

    // 3. Program SQE/AQE bases & Ring0 registers -> Start SQE -> Submit CP_ME_INIT (10 dwords)
    gpuW64(0x00816u, kVaSqe);         // CP_SQE_INSTR_BASE
    gpuW64(0x00818u, kVaAqe);         // CP_AQE_INSTR_BASE_0
    gpuW64(0x00800u, kVaRing);        // CP_RB_BASE
    gpuW(0x00802u, 0x0000020cu);      // CP_RB_CNTL (32 KiB, 32 B block)
    gpuW64(0x00804u, kVaMemptrs);     // CP_RB_RPTR_ADDR (BR shadow @ +0)
    gpuW64(0x00808u, kVaMemptrs + 8); // CP_RB_RPTR_ADDR_BV (BV shadow @ +8)

    NativeAdrenoRing nativeRing;
    if (useNativeRing) {
        NativeAdrenoRingIo io = {
            const_cast<GpuWin *>(&kgsl),
            [](void *p, uint32_t r, uint32_t v) { static_cast<GpuWin *>(p)->w32(r * 4u, v); return 0; },
            [](void *p, uint32_t r, uint32_t *v) { *v = static_cast<GpuWin *>(p)->r32(r * 4u); return 0; },
            [](void *) { __asm__ volatile("dsb sy" ::: "memory"); return 0; },
            nullptr, nullptr, nullptr,
        };
        NativeAdrenoRingCache cache = {
            nullptr,
            [](void *, const volatile uint32_t *p, size_t n) { cleanDcacheRange(const_cast<const uint32_t *>(p), n); return 0; },
            [](void *, volatile uint32_t *p, size_t n) { cleanDcacheRange(const_cast<uint32_t *>(p), n); return 0; },
        };
        if (nativeRing.attach(&io, &cache, gGpuRingBuf.va, kRingBytes, kVaRing,
                              gGpuMemptrsBuf.va, gGpuMemptrsBuf.size, kVaMemptrs) != kIOReturnSuccess) return false;
        cleanDcacheRange(gGpuMemptrsBuf.va, gGpuMemptrsBuf.size);
        cleanDcacheRange(gGpuRingBuf.va, kRingBytes);
    }
    gpuW(0x00815u, 1u); // CP_SQE_CNTL = START!
    const uint32_t sqeCntlRb = gpuR(0x00815u);

    auto *ring = reinterpret_cast<uint32_t *>(gGpuRingBuf.va);
    auto *memptrs = reinterpret_cast<uint32_t *>(gGpuMemptrsBuf.va);
    uint32_t wp = 0;
    uint32_t batch[10], count = 0; // longest bootstrap packet group: THREAD_CONTROL + ME_INIT
    auto emit = [&](uint32_t w) { if (useNativeRing) batch[count++] = w; else ring[wp++] = w; };
    auto kickAndWait = [&](uint32_t timeoutUs) -> bool {
        if (useNativeRing) {
            if (nativeRing.submitRaw(batch, count, &wp) != kIOReturnSuccess) return false;
            count = 0;
        } else {
            cleanDcacheRange(gGpuRingBuf.va, 4096u);
            gpuW(0x00807u, wp);
        }
        const uint64_t t0 = nowUs();
        while ((nowUs() - t0) < timeoutUs) {
            cleanDcacheRange(gGpuMemptrsBuf.va, 256u);
            const uint32_t rp = gpuR(0x00806u);
            const uint32_t sh = memptrs[0];
            if (rp == wp && sh == wp) return true;
            IODelay(100);
        }
        return false;
    };

    // CP_THREAD_CONTROL (0x17, 1) + CP_ME_INIT (0x48, 7) = 10 dwords
    emit(pm4Type7(0x17u, 1u));
    emit(0x08000000u); // CONCURRENT_BIN_DISABLE
    emit(pm4Type7(0x48u, 7u));
    emit(0x0000014bu); // MULTI_CONTEXT | ERROR_DETECTION | DEFAULT_RESET | NO_PERFCTR_SAVE | PWRUP_LIST
    emit(0x00000003u); // HW_CONTEXTS
    emit(0x20000000u); // ERROR_DETECT
    emit(0x00000002u); // OPERATION_MODE
    emit(kVaPwrup);    // PWRUP_LIST lo
    emit(0u);          // PWRUP_LIST hi
    emit(0x80000000u); // DYN_TRIPLETS

    const bool meInitOk = kickAndWait(250000u);
    const uint32_t rpAfterMe = gpuR(0x00806u);
    const uint32_t bvAfterMe = gpuR(0x0080au);
    cleanDcacheRange(gGpuMemptrsBuf.va, 256u);
    const uint32_t shAfterMe = memptrs[0];

    // 4. ZAP PAS 13 (gen81100_zap.mbn -> PAS_INIT_IMAGE -> copy PT_LOAD to 0x9959c000 -> PAS_MEM_SETUP -> AUTH_AND_RESET)
    int64_t zapInitRc = -99, zapMemRc = -99, zapAuthRc = -99;
    uint64_t zapInitX1 = 0, zapMemX1 = 0, zapAuthX1 = 0;
    bool secExitOk = false;
    if (meInitOk) {
        const volatile uint8_t *zf = &gNx819jGpuFwSlot.payload[gNx819jGpuFwSlot.hdr.zap_off];
        // Parse ELF32 PHDRs: ph0=header, ph1=PT_LOAD (relocatable), ph2=HASH
        const uint32_t phoff = rdLe32(zf + 28u);
        const uint32_t phnum = (uint32_t)(zf[44] | ((uint32_t)zf[45] << 8));
        uint32_t hdrSz = 0, hashOff = 0, hashSz = 0, loadOff = 0, loadFsz = 0, loadMsz = 0;
        for (uint32_t i = 0; i < phnum && i < 8u; ++i) {
            const uint32_t po = phoff + i * 32u;
            const uint32_t pt = rdLe32(zf + po + 0u);
            const uint32_t pof = rdLe32(zf + po + 4u);
            const uint32_t fsz = rdLe32(zf + po + 16u);
            const uint32_t msz = rdLe32(zf + po + 20u);
            const uint32_t flg = rdLe32(zf + po + 24u);
            if (i == 0u) hdrSz = fsz;
            else if ((flg & (7u << 24)) == (2u << 24)) { hashOff = pof; hashSz = fsz; }
            else if (pt == 1u && msz > 0u) { loadOff = pof; loadFsz = fsz; loadMsz = msz; }
        }
        ContigBuf metaBuf;
        if (hdrSz > 0u && hashSz > 0u && hdrSz + hashSz <= 4096u && loadFsz > 0u && loadMsz <= NX819J_GPU_SZ_ZAP &&
            metaBuf.alloc(4096u)) {
            for (uint32_t i = 0; i < hdrSz; ++i) metaBuf.va[i] = zf[i];
            for (uint32_t i = 0; i < hashSz; ++i) metaBuf.va[hdrSz + i] = zf[hashOff + i];
            cleanDcacheRange(metaBuf.va, 4096u);
            // SCM_ARGS(2, VAL=0, RW=2) -> arginfo = 2 | (0<<4) | (2<<6) = 0x82
            zapInitRc = scmCall(0x42000201u, 0x82u, 13ULL, metaBuf.pa, 0, 0, &zapInitX1, nullptr);
            if (zapInitRc == 0 && (uint32_t)zapInitX1 == 0u) {
                GpuWin zapMem;
                if (zapMem.open(NX819J_GPU_PA_ZAP, NX819J_GPU_SZ_ZAP)) {
                    for (uint32_t i = 0; i < 4096u; ++i) zapMem.base[i] = 0u;
                    for (uint32_t i = 0; i < loadFsz; ++i) zapMem.base[i] = zf[loadOff + i];
                    __asm__ volatile("dsb sy" ::: "memory");
                    zapMemRc = scmCall(0x42000202u, 3u, 13ULL, NX819J_GPU_PA_ZAP, 0x1000ULL, 0, &zapMemX1, nullptr);
                    if (zapMemRc == 0 && (uint32_t)zapMemX1 == 0u) {
                        zapAuthRc = scmCall(0x42000205u, 1u, 13ULL, 0, 0, 0, &zapAuthX1, nullptr);
                    }
                }
            }
        }
        // Exit secure mode via CP_SET_SECURE_MODE (0x66, 1) -> 0
        if (zapAuthRc == 0 && (uint32_t)zapAuthX1 == 0u) {
            emit(pm4Type7(0x66u, 1u));
            emit(0u);
            secExitOk = kickAndWait(250000u);
        }
    }

    // 5. Ring0 CP_MEM_WRITE + CP_EVENT_WRITE7 Fence Self-Test (proves live GPU DRAM DMA through CB0!)
    bool fenceOk = false;
    uint32_t testVal0 = 0, testVal1 = 0;
    if (meInitOk) {
        memptrs[4] = 0xdead0001u;
        memptrs[5] = 0xdead0002u;
        cleanDcacheRange(gGpuMemptrsBuf.va, 256u);

        // CP_MEM_WRITE (0x3d, 3): addr_lo, addr_hi, val
        emit(pm4Type7(0x3du, 3u));
        emit(kVaMemptrs + 16u);
        emit(0u);
        emit(0x12345678u);
        // CP_EVENT_WRITE7 (0x46, 4): CACHE_CLEAN(0x31)|WRITE_ENABLED(1<<27), addr_lo, addr_hi, val
        emit(pm4Type7(0x46u, 4u));
        emit(0x08000031u);
        emit(kVaMemptrs + 20u);
        emit(0u);
        emit(0xfeedfaceu);

        fenceOk = kickAndWait(250000u);
        cleanDcacheRange(gGpuMemptrsBuf.va, 256u);
        testVal0 = memptrs[4];
        testVal1 = memptrs[5];
    }

    const uint32_t globalPages = 2u << ((smmuIdr1 >> 28) & 7u);
    const uint32_t cb0Off = (globalPages + 0u) * 0x1000u;
    const uint32_t cb0Fsr = smmu.r32(cb0Off + 0x058u);
    const uint32_t cb0Far = smmu.r32(cb0Off + 0x060u);
    const uint32_t int0 = gpuR(0x0006au);
    const uint32_t cpGlb = gpuR(0x008b5u);
    const uint32_t rbbmSt = gpuR(0x00012u);
    uint32_t sqePcBr = 0;
    setPipe(1u);
    gpuW(0x008f0u, 0u);
    sqePcBr = gpuR(0x008f1u);
    setPipe(0u);

    snprintf(buf, sizeof(buf),
             "[nx-gpu] Stage-4A-5 CP+ZAP: ap=%lld sqe=%x me_ok=%d(rp=%u/%u bv=%u) "
             "zap=%lld/%x,%lld/%x,%lld/%x sec0=%d | fence_ok=%d val=%08x/%08x "
             "rbbm=%08x int0=%08x cpglb=%08x pc=%x cb0=%08x/%08x g2h=%08x\n",
             (long long)apRc, sqeCntlRb, meInitOk, rpAfterMe, shAfterMe, bvAfterMe,
             (long long)zapInitRc, (uint32_t)zapInitX1, (long long)zapMemRc, (uint32_t)zapMemX1,
             (long long)zapAuthRc, (uint32_t)zapAuthX1, secExitOk,
             fenceOk, testVal0, testVal1, rbbmSt, int0, cpGlb, sqePcBr, cb0Fsr, cb0Far,
             gmu.r32(NX819J_GMU_G2H_INTR_INFO));
    gpuLog(buf);
    if (!(apRc == 0 && secExitOk && meInitOk && fenceOk && testVal0 == 0x12345678u && testVal1 == 0xfeedfaceu))
        return false;
    if (!useNativeRing) return true;

    // A kernel-owned, read-only command buffer writes a different CB0 page through the IB path.
    constexpr uint32_t token = 0x4e583235;
    const uint32_t write[] = {pm4Type7(0x3d, 3), kVaResult, 0, token};
    memcpy(ib.va, write, sizeof(write));
    cleanDcacheRange(ib.va, sizeof(write));
    const uint32_t indirect[] = {pm4Type7(0x3f, 3), kVaIb, 0, 4};
    uint32_t fence = 0, observed = 0;
    IOReturn submit = nativeRing.submit(indirect, 4, &fence);
    NativeAdrenoRingClock clock = {nullptr, [](void *) { return nowUs(); }, [](void *) { spinUs(50); return 0; }};
    const bool retired = !submit && nativeRing.wait(fence, &clock, 250000, &observed) == NativeAdrenoRingFenceComplete;
    cleanDcacheRange(result.va, sizeof(token));
    const uint32_t pixel = *reinterpret_cast<volatile uint32_t *>(result.va);
    snprintf(buf, sizeof(buf), "[nx-gpu] R25 IB submit=%x fence=%u/%u data=%08x fsr=%08x\n",
             (unsigned)submit, fence, observed, pixel, smmu.r32(cb0Off + 0x58));
    gpuLog(buf);
    return retired && observed == fence && pixel == token;
}

bool runStage4a3GmuColdStart(const GpuWin &smmu, uint32_t idr1,
                             const GpuWin &gmu, const GpuWin &rscc, const GpuWin &kgsl) {
    char buf[256];
    if (!gpuFwMagicMatch(gNx819jGpuFwSlot.hdr.magic) ||
        (gNx819jGpuFwSlot.hdr.flags & NX819J_GPUFW_FLAG_VALID) == 0u ||
        gNx819jGpuFwSlot.hdr.gmu_len == 0u ||
        gNx819jGpuFwSlot.hdr.gmu_off + gNx819jGpuFwSlot.hdr.gmu_len > NX819J_GPUFW_CAPACITY) {
        gpuLog("[nx-gpu] Stage-4A-3: fw-slot empty (run tools/inject_gpu_fw.py to inject gen81100_gmu.bin)\n");
        return false;
    }

    const volatile uint8_t *fwBase = &gNx819jGpuFwSlot.payload[gNx819jGpuFwSlot.hdr.gmu_off];
    const uint32_t fwLen = gNx819jGpuFwSlot.hdr.gmu_len;
    snprintf(buf, sizeof(buf), "[nx-gpu] Stage-4A-3: gen81100_gmu.bin present (%u B) — building SMMU CB2 & loading GMU\n",
             fwLen);
    gpuLog(buf);

    // 1. Setup CB2 tables + standard GMU regions (PERSIST 16K, LOG 16K, HFI 16K)
    if (!gGmuCb2.initTables() || !gGmuPersist.alloc(0x4000u) ||
        !gGmuLogBuf.alloc(NX819J_GMU_LOG_BYTES) || !gGmuHfiBuf.alloc(NX819J_GMU_HFI_BYTES)) {
        gpuLog("[nx-gpu] Stage-4A-3 FAIL: ContigBuf allocation failed\n");
        return false;
    }
    if (!gGmuCb2.mapRange(NX819J_GMU_VA_PERSIST, gGmuPersist.pa, 0x4000u) ||
        !gGmuCb2.mapRange(NX819J_GMU_VA_LOG, gGmuLogBuf.pa, NX819J_GMU_LOG_BYTES) ||
        !gGmuCb2.mapRange(NX819J_GMU_VA_HFI, gGmuHfiBuf.pa, NX819J_GMU_HFI_BYTES)) {
        gpuLog("[nx-gpu] Stage-4A-3 FAIL: CB2 fixed map failed\n");
        return false;
    }

    // 2. B1/B2: Assert CM3 reset, mask & clear GMU/AO interrupts
    gmu.w32(NX819J_GMU_CM3_SYSRESET, 1u);
    gmu.w32(NX819J_GMU_AO_HOST_INTR_MSK, 0xffffffffu);
    gmu.w32(NX819J_GMU_G2H_INTR_MASK, 0xffffffffu);
    gmu.w32(NX819J_GMU_AO_HOST_INTR_CLR, 0xffffffffu);
    gmu.w32(NX819J_GMU_G2H_INTR_CLR, 0xffffffffu);

    // B3: Wake RSCC if asleep (A840/A850 uses bit30; check bit16/bit30)
    const uint32_t rscSt = rscc.r32(NX819J_RSCC_STATUS0_DRV0);
    if (rscSt & ((1u << 30) | (1u << 16))) {
        gmu.w32(NX819J_GMU_RSCC_CTRL_REQ, 1u << 1);
        for (int i = 0; i < 1000; ++i) {
            if (gmu.r32(NX819J_GMU_RSCC_CTRL_ACK) & (1u << 1)) break;
            IODelay(10);
        }
        gmu.w32(NX819J_GMU_RSCC_CTRL_REQ, 0u);
    }

    // 3. Parse gen81100_gmu.bin blocks: write ITCM/DTCM via MMIO, allocate & map DDR blocks in CB2
    uint32_t off = 0, tcmWords = 0, ddrMapped = 0;
    while (off + 16u <= fwLen) {
        const uint32_t addr = rdLe32(fwBase + off + 0u);
        const uint32_t size = rdLe32(fwBase + off + 4u);
        const uint32_t type = rdLe32(fwBase + off + 8u);
        const uint32_t val  = rdLe32(fwBase + off + 12u);
        off += 16u;
        if (off + size > fwLen) break;

        if (size == 0u) {
            // Prealloc metadata block (type 1 = DDR/TCM prealloc, type 7 = persist already mapped)
            if (type == 1u && addr >= 0x00100000u && addr < 0x00400000u && gGmuDdrCount < 8u) {
                if (gGmuDdrBufs[gGmuDdrCount].alloc(val) &&
                    gGmuCb2.mapRange(addr, gGmuDdrBufs[gGmuDdrCount].pa, gGmuDdrBufs[gGmuDdrCount].size)) {
                    ddrMapped += (uint32_t)gGmuDdrBufs[gGmuDdrCount].size;
                    ++gGmuDdrCount;
                }
            }
            continue;
        }
        if (type == 0xefbeaddeu) {
            if (addr < 0x00004000u && (addr + size) <= 0x00004000u) {
                // ITCM
                for (uint32_t b = 0; b + 4u <= size; b += 4u) {
                    gmu.w32(NX819J_GMU_ITCM_START + addr + b, rdLe32(fwBase + off + b));
                    ++tcmWords;
                }
            } else if (addr >= 0x10004000u && (addr + size) <= 0x10008000u) {
                // DTCM
                const uint32_t rel = addr - 0x10004000u;
                for (uint32_t b = 0; b + 4u <= size; b += 4u) {
                    gmu.w32(NX819J_GMU_DTCM_START + rel + b, rdLe32(fwBase + off + b));
                    ++tcmWords;
                }
            } else if (addr >= 0x00004000u && addr < 0x00400000u && gGmuDdrCount < 8u) {
                // DDR ICACHE/DATA block (e.g. blk[20]: addr=0x00004000, size=148416 B)
                ContigBuf &db = gGmuDdrBufs[gGmuDdrCount];
                if (db.alloc(size)) {
                    for (uint32_t b = 0; b < size; ++b) db.va[b] = fwBase[off + b];
                    cleanDcacheRange(db.va, db.size);
                    if (gGmuCb2.mapRange(addr, db.pa, db.size)) {
                        ddrMapped += (uint32_t)db.size;
                        ++gGmuDdrCount;
                    }
                }
            }
        }
        off += size;
    }

    // 4. Program SMMU CB2 (SID 5 -> CB2)
    if (!gGmuCb2.programSmmuCb2(smmu, idr1)) {
        gpuLog("[nx-gpu] Stage-4A-3 FAIL: SMMU CB2 enable failed\n");
        return false;
    }

    // 5. Initialize HFI queue table + 3 queues (CMDQ=0, MSGQ=1, DBGQ=2) at 0x60008000
    auto *hfi = reinterpret_cast<uint32_t *>(gGmuHfiBuf.va);
    memset(hfi, 0, NX819J_GMU_HFI_BYTES);
    hfi[0] = 0u;
    hfi[1] = 24u + 3u * 48u; // table header (6 dwords) + 3 queue headers (12 dwords each)
    hfi[2] = 6u;             // qhdr0 offset in dwords
    hfi[3] = 12u;            // qhdr size in dwords
    hfi[4] = 3u;             // num queues
    hfi[5] = 3u;             // active queues
    for (uint32_t q = 0; q < 3u; ++q) {
        uint32_t *qh = hfi + 6u + q * 12u;
        const uint32_t qByteOff = 0x1000u + q * 0x1000u; // 4 KiB (1024 dwords) per queue
        qh[0] = 1u;                                      // STATUS = ENABLED
        qh[1] = NX819J_GMU_VA_HFI + qByteOff;            // START_ADDR (GMU IOVA)
        qh[2] = (10u << 8) | q;                          // TYPE = (priority 10 << 8) | id
        qh[3] = 1024u;                                   // QUEUE_SIZE in dwords
        qh[4] = 0u;                                      // MSG_SIZE
        qh[5] = 0u;                                      // DROPPED
        qh[6] = 1u;                                      // RX_WATERMARK
        qh[7] = 1u;                                      // TX_WATERMARK
        qh[8] = 1u;                                      // RX_REQUEST
        qh[9] = 0u;                                      // TX_REQUEST
        qh[10] = 0u;                                     // READ_INDEX
        qh[11] = 0u;                                     // WRITE_INDEX
    }
    cleanDcacheRange(gGmuHfiBuf.va, NX819J_GMU_HFI_BYTES);

    // 6. B5/B6: Read back DTCM versions & program Gen8 GMU + GBIF CX registers
    const uint32_t coreVer = gmu.r32(NX819J_GMU_DTCM_CORE_VER);
    const uint32_t pwrVer = gmu.r32(NX819J_GMU_DTCM_PWR_VER);
    const uint32_t hfiVer = gmu.r32(NX819J_GMU_DTCM_HFI_VER);
    const uint32_t itcm0 = gmu.r32(NX819J_GMU_ITCM_START);

    gmu.w32(NX819J_GMU_RPMH_PWR_STATE, 0xfu);
    gmu.w32(NX819J_GMU_CX_FALNEXT_INTF, 1u);
    gmu.w32(NX819J_GMU_CX_FAL_INTF, 1u);
    gmu.w32(NX819J_GMU_FW_INIT_RESULT, 0u);
    gmu.w32(NX819J_GMU_CM3_BOOT_CFG, 0x2u);
    gmu.w32(NX819J_GMU_HFI_QTBL_ADDR, NX819J_GMU_VA_HFI);
    gmu.w32(NX819J_GMU_HFI_QTBL_INFO, 1u);
    gmu.w32(NX819J_GMU_AHB_FENCE_R0, 0x80c808c0u); // Linux Gen8 lower bound 0x8c0
    gmu.w32(NX819J_GMU_CM3_CFG, 0x4052u);
    kgsl.w32(NX819J_GBIF_QSB_SIDE0, 0x00071e20u);
    kgsl.w32(NX819J_GBIF_QSB_SIDE1, 0x00071e20u);
    kgsl.w32(NX819J_GBIF_QSB_SIDE2, 0x00071e20u);
    kgsl.w32(NX819J_GBIF_QSB_SIDE3, 0x00071e20u);
    kgsl.w32(NX819J_GBIF_CX_CONFIG, 0x20023000u);
    gmu.w32(NX819J_GMU_MRC_GBIF_QOS, 0x33u);
    kgsl.w32(NX819J_GBIF_HALT, 1u << 3);
    gmu.w32(NX819J_GMU_GENERAL_9, 0u);
    uint32_t gmuCid = NX819J_GPU_GMU_CHIP_ID;
    (void)PE_parse_boot_argn("nx-gmu-cid", &gmuCid, sizeof(gmuCid));
    gmu.w32(NX819J_GMU_GENERAL_10, gmuCid);
    gmu.w32(NX819J_GMU_GENERAL_8, (NX819J_GMU_VA_LOG & 0xfffff000u) | ((NX819J_GMU_LOG_BYTES / 0x1000u) - 1u));
    gmu.w32(NX819J_GMU_SYS_BUS_CFG, 1u);
    gmu.w32(NX819J_GMU_ICACHE_CFG, 1u);
    gmu.w32(NX819J_GMU_DCACHE_CFG, 1u);

    // 7. B7: Release CM3_SYSRESET and poll CM3_FW_INIT_RESULT (up to 100 ms)
    const uint64_t t0 = nowUs();
    gmu.w32(NX819J_GMU_CM3_SYSRESET, 0u);
    uint32_t initRes = 0;
    bool fwReady = false;
    while ((nowUs() - t0) < 100000ull) {
        initRes = gmu.r32(NX819J_GMU_FW_INIT_RESULT);
        if ((initRes & 0x1ffu) == 0x100u || initRes == 0xbabefaceu) {
            fwReady = true;
            break;
        }
        if (initRes & 0xe00u) break; // NMI/reset fault
        IODelay(100);
    }
    const uint32_t initUs = (uint32_t)(nowUs() - t0);

    // 8. B8: If CM3 ready, trigger HFI_CTRL_INIT and poll HFI_CTRL_STATUS (up to 500 ms)
    uint32_t hfiSts = 0;
    bool hfiReady = false;
    if (fwReady) {
        gmu.w32(NX819J_GMU_G2H_INTR_CLR, 0xffffffffu);
        gmu.w32(NX819J_GMU_HFI_CTRL_INIT, 1u);
        const uint64_t t1 = nowUs();
        while ((nowUs() - t1) < 500000ull) {
            hfiSts = gmu.r32(NX819J_GMU_HFI_CTRL_STATUS);
            if (hfiSts & 1u) {
                hfiReady = true;
                break;
            }
            IODelay(200);
        }
    }

    const uint32_t globalPages = 2u << ((idr1 >> 28) & 7u);
    const uint32_t cb2Off = (globalPages + 2u) * 0x1000u;
    const uint32_t cb2Fsr = smmu.r32(cb2Off + 0x058u);
    const uint32_t cb2Fsynr0 = smmu.r32(cb2Off + 0x068u);
    const uint32_t cb2FarLo = smmu.r32(cb2Off + 0x060u);
    snprintf(buf, sizeof(buf),
             "[nx-gpu] Stage-4A-3 RESULT: tcm_w=%u ddr=%u itcm0=%08x ver=%08x/%08x/%08x | "
             "fw_ok=%d init=%08x(%uus) hfi_ok=%d hfi=%08x g2h=%08x ao=%08x cb2_fsr=%08x syn=%08x far=%08x\n",
             tcmWords, ddrMapped, itcm0, coreVer, pwrVer, hfiVer,
             fwReady, initRes, initUs, hfiReady, hfiSts,
             gmu.r32(NX819J_GMU_G2H_INTR_INFO), gmu.r32(NX819J_GMU_AO_HOST_INTR_STS),
             cb2Fsr, cb2Fsynr0, cb2FarLo);
    gpuLog(buf);
    return fwReady && hfiReady;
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

// Stage-4B (nx-gpu>=6): Full Adreno 850v2 NativeAdrenoABI v2 + A830Smmu + NativeAdrenoGpuContext +
// A830Cp (UBWC 7.0 / 18 MiB GMEM / BV RTWROVF mask) + ZAP PAS 13 + A830Fence + NativeAdrenoSubmit +
// NativeAdrenoPublish + AGXAccelerator (MetalPluginName="NativeAdrenoMetal")!
bool runStage4bAdreno850Publish(const GpuWin &smmu, const GpuWin &kgsl, const GpuWin &gmu, const GpuWin &cxMisc) {
    char buf[384];
    const uint32_t sqeLen = gNx819jGpuFwSlot.hdr.sqe_len;
    const uint32_t aqeLen = gNx819jGpuFwSlot.hdr.aqe_len;
    const uint32_t zapLen = gNx819jGpuFwSlot.hdr.zap_len;
    if (sqeLen <= 4u || aqeLen <= 4u || zapLen < 64u ||
        gNx819jGpuFwSlot.hdr.sqe_off + sqeLen > NX819J_GPUFW_CAPACITY ||
        gNx819jGpuFwSlot.hdr.aqe_off + aqeLen > NX819J_GPUFW_CAPACITY ||
        gNx819jGpuFwSlot.hdr.zap_off + zapLen > NX819J_GPUFW_CAPACITY) {
        gpuLog("[nx-gpu] Stage-4B FAIL: missing SQE/AQE/ZAP firmware in fw-slot\n");
        return false;
    }

    adreno830_profile_value = A830ProfileAnnibale;

    static A830Smmu gSmmu;
    static NativeAdrenoGpuContext gGpuCtx;
    static NativeAdrenoRing gRing;
    static A830Cp gCp;
    static A830Irq gIrq;
    static A830Fence gFence;
    static NativeAdrenoTimer gTimer;
    static NativeAdrenoSubmit gSubmit;
    static NativeAdrenoAbiDeviceInfo gInfo;
    static A830SmmuMmio gSmmuMmio;
    static ArmSmmu4KIo gSmmuIo;
    static NativeAdrenoRingClock gRingClock;
    static NativeAdrenoRingIo gRingIo;
    static NativeAdrenoRingCache gRingCache;
    static A830CpIo gCpIo;
    static A830CpSmmu gCpSmmu;
    static NativeAdrenoTimeIo gTimeIo;
    static IOLock *gMmioLock = nullptr;
    if (!gMmioLock) gMmioLock = IOLockAlloc();

    // 1. Bind & survey GPU SMMU v500, leaving already-running GMU CB2 (SID 5, SMR[1]) completely untouched
    //    by assigning unused dummy cb_gmu=4, slot_gmu=4, sid_gmu=7.
    gSmmuMmio = {smmu.base, (size_t)NX819J_GPU_SZ_SMMU};
    IOReturn r = A830SmmuBindMmio(&gSmmuMmio, &gSmmuIo);
    if (r != kIOReturnSuccess) {
        snprintf(buf, sizeof(buf), "[nx-gpu] Stage-4B FAIL: A830SmmuBindMmio rc=0x%x\n", (unsigned)r);
        gpuLog(buf);
        return false;
    }
    A830SmmuConfig smmuCfg = {};
    smmuCfg.io = &gSmmuIo;
    smmuCfg.phys = NX819J_GPU_PA_SMMU;
    smmuCfg.platform.cookie = nullptr;
    smmuCfg.platform.now_us = [](void *) -> uint64_t { return nowUs(); };
    smmuCfg.platform.delay_us = [](void *, uint32_t us) { IODelay(us); };
    smmuCfg.platform.aperture = [](void *, uint32_t cb, int64_t *x0) -> int {
        uint64_t x1 = 0;
        const uint64_t mask = (cb < 32u) ? (0xffff0000ULL | (uint64_t)cb) : 0xffff0000ULL;
        const int64_t rc = scmCall(0x42000c1bu, 4u, mask, 0xffffffffu, 0xffffffffu, 0xffffffffu, &x1, nullptr);
        if (x0) *x0 = rc ? rc : (int64_t)x1;
        return (rc == 0 && (uint32_t)x1 == 0u) ? 0 : -1;
    };
    smmuCfg.actlr = 0x303u;
    smmuCfg.cb_gpu = 0u;
    smmuCfg.cb_gmu = 4u;    // unused dummy — preserves live GMU CB2!
    smmuCfg.slot_gpu = 0u;
    smmuCfg.slot_lpac = 3u;
    smmuCfg.slot_gmu = 4u;  // unused dummy — preserves live GMU SMR[1]!
    smmuCfg.sid_gpu = NX819J_GPU_SID_USER;
    smmuCfg.sid_lpac = NX819J_GPU_SID_LPAC;
    smmuCfg.sid_gmu = 7u;   // unused dummy — preserves live GMU SID 5!
    smmuCfg.status = &adreno830_status;

    A830SmmuSurvey survey = {};
    if ((r = gSmmu.init(smmuCfg)) != kIOReturnSuccess ||
        (r = gSmmu.survey(&survey)) != kIOReturnSuccess ||
        (r = gSmmu.releaseCacheLock()) != kIOReturnSuccess ||
        (r = gSmmu.clearGlobalFault()) != kIOReturnSuccess ||
        (r = gSmmu.resetBank(0u)) != kIOReturnSuccess) {
        const auto &f = gSmmu.failure();
        snprintf(buf, sizeof(buf), "[nx-gpu] Stage-4B FAIL: SMMU init/survey rc=0x%x step=0x%x reason=%u reg=0x%llx val=0x%llx\n",
                 (unsigned)r, f.step, f.reason, (unsigned long long)f.reg, (unsigned long long)f.value);
        gpuLog(buf);
        return false;
    }

    // 2. Bring up NativeAdrenoGpuContext (CB0 SID 0 + LPAC SID 1, 16 GiB VA w/ 4 GiB fallback)
    //    Default nx-gpu-coh=2 (OwnedCoherent cached WB pool matching Turnip/metal2vulkan-runtime HOST_CACHED|COHERENT).
    uint32_t gpuCoh = 2u;
    (void)PE_parse_boot_argn("nx-gpu-coh", &gpuCoh, sizeof(gpuCoh));
    uint32_t poolMib = 384u;
    (void)PE_parse_boot_argn("nx-gpu-pool", &poolMib, sizeof(poolMib));
    uint32_t vaGib = 16u;
    (void)PE_parse_boot_argn("nx-gpu-va", &vaGib, sizeof(vaGib));
    if (vaGib != 2u && vaGib != 4u && vaGib != 16u) vaGib = 16u;

    NativeAdrenoGpuContextConfig ctxCfg = {};
    ctxCfg.programmer = gSmmu.programmer();
    ctxCfg.bank = 0u;
    ctxCfg.asid = 1u;
    ctxCfg.slot = survey.slot_gpu;
    ctxCfg.lpac_slot = survey.slot_lpac;
    ctxCfg.sid = NX819J_GPU_SID_USER;
    ctxCfg.lpac_sid = NX819J_GPU_SID_LPAC;
    ctxCfg.output_bits = survey.output_bits;
    ctxCfg.aperture_gib = vaGib;
    ctxCfg.pool_mib = poolMib;
    ctxCfg.write_combined_pool = (gpuCoh < 2u);

    NativeAdrenoGmuContextReport ctxRep = {};
    r = gGpuCtx.bringUp(ctxCfg, nullptr, &ctxRep);
    if (r != kIOReturnSuccess) {
        snprintf(buf, sizeof(buf), "[nx-gpu] Stage-4B FAIL: GpuContext bringUp rc=0x%x step=%u mm=%x\n",
                 (unsigned)r, ctxRep.step, ctxRep.program.mismatch);
        gpuLog(buf);
        return false;
    }
    (void)gSmmu.grantAperture(0u);
    int64_t apX0 = 0;
    const uint32_t apState = gSmmu.apertureState(&apX0);

    NativeAdrenoGpuBuffer bufs[GpuBufferCount] = {};
    if ((r = gGpuCtx.buffers(bufs)) != kIOReturnSuccess) {
        snprintf(buf, sizeof(buf), "[nx-gpu] Stage-4B FAIL: GpuContext buffers rc=0x%x\n", (unsigned)r);
        gpuLog(buf);
        return false;
    }
    snprintf(buf, sizeof(buf),
             "[nx-gpu] Stage-4B CB0 OK: va=%uGiB in=%ub out=%ub pool=%uMiB tables=%u slots=%u/%u ap=%u(%lld)\n",
             (unsigned)(gGpuCtx.apertureBytes() >> 30), gGpuCtx.inputBits(), gGpuCtx.outputBits(),
             gGpuCtx.poolMib(), ctxRep.table_pages, survey.slot_gpu, survey.slot_lpac, apState, (long long)apX0);
    gpuLog(buf);

    // 3. Stage SQE & AQE microcode into WC GPU kernel buffers
    size_t sqeCopied = 0, aqeCopied = 0;
    const uint8_t *sqeSrc = const_cast<const uint8_t *>(
        reinterpret_cast<const volatile uint8_t *>(&gNx819jGpuFwSlot.payload[gNx819jGpuFwSlot.hdr.sqe_off]));
    const uint8_t *aqeSrc = const_cast<const uint8_t *>(
        reinterpret_cast<const volatile uint8_t *>(&gNx819jGpuFwSlot.payload[gNx819jGpuFwSlot.hdr.aqe_off]));
    if ((r = A830Cp::stageMicrocode(sqeSrc, sqeLen, const_cast<void *>(bufs[GpuBufferSqe].cpu),
                                    (size_t)bufs[GpuBufferSqe].bytes, &sqeCopied)) != kIOReturnSuccess ||
        (r = A830Cp::stageMicrocode(aqeSrc, aqeLen, const_cast<void *>(bufs[GpuBufferAqe].cpu),
                                    (size_t)bufs[GpuBufferAqe].bytes, &aqeCopied)) != kIOReturnSuccess) {
        snprintf(buf, sizeof(buf), "[nx-gpu] Stage-4B FAIL: stageMicrocode rc=0x%x sqe=%u/%llu aqe=%u/%llu\n",
                 (unsigned)r, sqeLen, (unsigned long long)bufs[GpuBufferSqe].bytes,
                 aqeLen, (unsigned long long)bufs[GpuBufferAqe].bytes);
        gpuLog(buf);
        return false;
    }
    __asm__ volatile("dsb sy" ::: "memory");

    // 4. Attach NativeAdrenoRing + A830Cp (routing GPU <0x10000 -> kgsl, GMU >=0xDC00 -> gmu)
    struct CpWins { const GpuWin *kgsl; const GpuWin *gmu; };
    static CpWins gCpWins = {};
    gCpWins.kgsl = &kgsl;
    gCpWins.gmu = &gmu;

    gRingIo = {};
    gRingIo.cookie = &gCpWins;
    gRingIo.write32 = [](void *c, uint32_t reg, uint32_t val) -> int {
        static_cast<CpWins *>(c)->kgsl->w32((uint64_t)reg * 4ULL, val);
        return 0;
    };
    gRingIo.read32 = [](void *c, uint32_t reg, uint32_t *val) -> int {
        *val = static_cast<CpWins *>(c)->kgsl->r32((uint64_t)reg * 4ULL);
        return 0;
    };
    gRingIo.barrier = [](void *) -> int { __asm__ volatile("dsb sy" ::: "memory"); return 0; };
    gRingIo.fence_cookie = &gCpWins;
    gRingIo.fence_status = [](void *c, int clear, uint32_t *st) -> int {
        const GpuWin *gm = static_cast<CpWins *>(c)->gmu;
        *st = gm->r32(A830_GMU_REG_BYTE(A8XX_GMUAO_AHB_FENCE_STATUS));
        if (clear && *st) gm->w32(A830_GMU_REG_BYTE(A8XX_GMUAO_AHB_FENCE_STATUS_CLR), A830_AHB_FENCE_STATUS_CLR_VALUE);
        return 0;
    };
    gRingIo.delay_us = [](void *, uint32_t us) { IODelay(us); };

    gRingCache = {};
    if ((r = gRing.attach(&gRingIo, &gRingCache,
                          const_cast<void *>(bufs[GpuBufferRing].cpu), (size_t)bufs[GpuBufferRing].bytes, bufs[GpuBufferRing].iova,
                          const_cast<void *>(bufs[GpuBufferMemptrs].cpu), (size_t)bufs[GpuBufferMemptrs].bytes, bufs[GpuBufferMemptrs].iova)) != kIOReturnSuccess) {
        snprintf(buf, sizeof(buf), "[nx-gpu] Stage-4B FAIL: ring.attach rc=0x%x\n", (unsigned)r);
        gpuLog(buf);
        return false;
    }
    memset(const_cast<void *>(bufs[GpuBufferPwrup].cpu), 0, (size_t)bufs[GpuBufferPwrup].bytes);
    __asm__ volatile("dsb sy" ::: "memory");

    gCpIo = {};
    gCpIo.cookie = &gCpWins;
    gCpIo.write32 = [](void *c, uint32_t reg, uint32_t val) -> int {
        auto *w = static_cast<CpWins *>(c);
        if (A830_GPU_REG_IN_WINDOW(reg)) w->kgsl->w32(A830_GPU_REG_BYTE(reg), val);
        else if (A830_GMU_REG_IN_WINDOW(reg)) w->gmu->w32(A830_GMU_REG_BYTE(reg), val);
        else return -1;
        return 0;
    };
    gCpIo.read32 = [](void *c, uint32_t reg, uint32_t *val) -> int {
        auto *w = static_cast<CpWins *>(c);
        if (A830_GPU_REG_IN_WINDOW(reg)) *val = w->kgsl->r32(A830_GPU_REG_BYTE(reg));
        else if (A830_GMU_REG_IN_WINDOW(reg)) *val = w->gmu->r32(A830_GMU_REG_BYTE(reg));
        else return -1;
        return 0;
    };
    gCpIo.barrier = [](void *) -> int { __asm__ volatile("dsb sy" ::: "memory"); return 0; };
    gCpIo.sleep_us = [](void *, uint32_t us) { IODelay(us); };
    gCpIo.delay_us = [](void *, uint32_t us) { IODelay(us); };
    gCpIo.now_us = [](void *) -> uint64_t { return nowUs(); };
    gCpIo.lock = [](void *) { if (gMmioLock) IOLockLock(gMmioLock); };
    gCpIo.unlock = [](void *) { if (gMmioLock) IOLockUnlock(gMmioLock); };

    gCpSmmu = {};
    gCpSmmu.cookie = &gSmmu;
    gCpSmmu.lpacRoute = [](void *c, uint32_t *rb) -> IOReturn { return static_cast<A830Smmu *>(c)->lpacRouted(rb); };
    gCpSmmu.recordSticky = [](void *c) { static_cast<A830Smmu *>(c)->recordSticky(); };

    A830HwInitConfig hwCfg = A830HwInitDefaults();
    hwCfg.ubwc_mode = NX819J_GPU_UBWC_MODE; // UBWC 7.0 (Hawi)
    hwCfg.highest_bank_bit = 16u;
    hwCfg.min_access_length = 32u;
    hwCfg.gmem_base = GpuGmemIova;
    hwCfg.uche_trap_base = A830_UCHE_TRAP_ADDR;
    hwCfg.llcc_scid = 0u;

    uint32_t meFence = 0;
    if ((r = gCp.attach(&gCpIo, &gRing, &gCpSmmu)) != kIOReturnSuccess ||
        (r = gCp.hwInit(hwCfg)) != kIOReturnSuccess ||
        (r = gCp.loadMicrocode(GpuSqeIova, GpuAqeIova)) != kIOReturnSuccess ||
        (r = gCp.startRing(bufs[GpuBufferRing].iova, bufs[GpuBufferRing].bytes, bufs[GpuBufferMemptrs].iova)) != kIOReturnSuccess ||
        (r = gCp.startCp(GpuPwrupIova, &meFence)) != kIOReturnSuccess) {
        const auto &f = gCp.failure();
        gCp.dumpStall(&adreno830_status);
        const auto &st = gCp.stall();
        snprintf(buf, sizeof(buf),
                 "[nx-gpu] Stage-4B FAIL: CP init/start rc=0x%x step=0x%x reason=%u reg=0x%llx val=0x%llx exp=0x%llx "
                 "rp=%u/%u rbbm=%08x cx=%08x int0=%08x pc=%x\n",
                 (unsigned)r, f.step, f.reason, (unsigned long long)f.reg, (unsigned long long)f.value,
                 (unsigned long long)f.expect, st.rptr, st.shadow_rptr, st.rbbm_status, st.cx_busy, st.int0_status,
                 st.pipe[0].sqe_stat[0]);
        gpuLog(buf);
        return false;
    }

    // 5. Authenticate ZAP PAS 13 (gen81100_zap.mbn -> 0x9959c000) & finishSecure (CP_SET_SECURE_MODE 0 + GMEM_PROTECT + pwrup)
    int64_t zapInitRc = -99, zapMemRc = -99, zapAuthRc = -99;
    uint64_t zapInitX1 = 0, zapMemX1 = 0, zapAuthX1 = 0;
    {
        const volatile uint8_t *zf = &gNx819jGpuFwSlot.payload[gNx819jGpuFwSlot.hdr.zap_off];
        const uint32_t phoff = rdLe32(zf + 28u);
        const uint32_t phnum = (uint32_t)(zf[44] | ((uint32_t)zf[45] << 8));
        uint32_t hdrSz = 0, hashOff = 0, hashSz = 0, loadOff = 0, loadFsz = 0, loadMsz = 0;
        for (uint32_t i = 0; i < phnum && i < 8u; ++i) {
            const uint32_t po = phoff + i * 32u;
            const uint32_t pt = rdLe32(zf + po + 0u);
            const uint32_t pof = rdLe32(zf + po + 4u);
            const uint32_t fsz = rdLe32(zf + po + 16u);
            const uint32_t msz = rdLe32(zf + po + 20u);
            const uint32_t flg = rdLe32(zf + po + 24u);
            if (i == 0u) hdrSz = fsz;
            else if ((flg & (7u << 24)) == (2u << 24)) { hashOff = pof; hashSz = fsz; }
            else if (pt == 1u && msz > 0u) { loadOff = pof; loadFsz = fsz; loadMsz = msz; }
        }
        ContigBuf metaBuf;
        if (hdrSz > 0u && hashSz > 0u && hdrSz + hashSz <= 4096u && loadFsz > 0u && loadMsz <= NX819J_GPU_SZ_ZAP &&
            metaBuf.alloc(4096u)) {
            for (uint32_t i = 0; i < hdrSz; ++i) metaBuf.va[i] = zf[i];
            for (uint32_t i = 0; i < hashSz; ++i) metaBuf.va[hdrSz + i] = zf[hashOff + i];
            cleanDcacheRange(metaBuf.va, 4096u);
            zapInitRc = scmCall(0x42000201u, 0x82u, 13ULL, metaBuf.pa, 0, 0, &zapInitX1, nullptr);
            if (zapInitRc == 0 && (uint32_t)zapInitX1 == 0u) {
                GpuWin zapMem;
                if (zapMem.open(NX819J_GPU_PA_ZAP, NX819J_GPU_SZ_ZAP)) {
                    for (uint32_t i = 0; i < 4096u; ++i) zapMem.base[i] = 0u;
                    for (uint32_t i = 0; i < loadFsz; ++i) zapMem.base[i] = zf[loadOff + i];
                    __asm__ volatile("dsb sy" ::: "memory");
                    zapMemRc = scmCall(0x42000202u, 3u, 13ULL, NX819J_GPU_PA_ZAP, 0x1000ULL, 0, &zapMemX1, nullptr);
                    if (zapMemRc == 0 && (uint32_t)zapMemX1 == 0u) {
                        zapAuthRc = scmCall(0x42000205u, 1u, 13ULL, 0, 0, 0, &zapAuthX1, nullptr);
                    }
                }
            }
        }
    }
    if (zapAuthRc != 0 || (uint32_t)zapAuthX1 != 0u) {
        snprintf(buf, sizeof(buf), "[nx-gpu] Stage-4B FAIL: ZAP PAS 13 init=%lld/%x mem=%lld/%x auth=%lld/%x\n",
                 (long long)zapInitRc, (uint32_t)zapInitX1, (long long)zapMemRc, (uint32_t)zapMemX1,
                 (long long)zapAuthRc, (uint32_t)zapAuthX1);
        gpuLog(buf);
        return false;
    }
    r = gCp.finishSecure(const_cast<void *>(bufs[GpuBufferPwrup].cpu), A830_T_CP_IDLE_US);
    if (r != kIOReturnSuccess) {
        const auto &f = gCp.failure();
        snprintf(buf, sizeof(buf), "[nx-gpu] Stage-4B FAIL: finishSecure rc=0x%x step=0x%x reason=%u reg=0x%llx\n",
                 (unsigned)r, f.step, f.reason, (unsigned long long)f.reg);
        gpuLog(buf);
        return false;
    }

    // 6. Start A830Irq + attach GICv3.1 ESPI 4460 (kgsl_3d0_irq) with fence-only mask + automatic polled fallback
    //    if selftest sees zero fence IRQs (exact Adreno830Start.cpp:1873 selfTestPolled contract!).
    uint32_t gpuIrqEn = 1u;
    (void)PE_parse_boot_argn("nx-gpu-irq", &gpuIrqEn, sizeof(gpuIrqEn));
    A830IrqConfig irqCfg = {};
    irqCfg.gpu = a830MmioDirect(kgsl.base);
    irqCfg.gmu = a830MmioDirect(gmu.base);
    irqCfg.cx_misc = a830MmioDirect(cxMisc.base);
    irqCfg.fence = &gFence;
    irqCfg.hooks.lockMmio = [](void *) { if (gMmioLock) IOLockLock(gMmioLock); };
    irqCfg.hooks.unlockMmio = [](void *) { if (gMmioLock) IOLockUnlock(gMmioLock); };
    irqCfg.hooks.retire = [](void *, uint32_t) { native_adreno_retire_completed(); };
    irqCfg.hooks.smmuSnapshot = [](void *, uint32_t *fsr, uint64_t *far) {
        uint32_t fs[2] = {};
        uint64_t fa[2] = {};
        gSmmu.snapshot(fs, fa);
        if (fsr) *fsr = fs[0];
        if (far) *far = fa[0];
    };
    irqCfg.own_mask = gpuIrqEn ? uint32_t(A830_INT_MASK_FENCE_ONLY) : 0u;
    if ((r = gIrq.start(irqCfg)) != kIOReturnSuccess) {
        snprintf(buf, sizeof(buf), "[nx-gpu] Stage-4B FAIL: irq.start rc=0x%x\n", (unsigned)r);
        gpuLog(buf);
        return false;
    }
    const A830FenceConfig fenceCfg = {
        reinterpret_cast<volatile uint32_t *>(const_cast<void *>(bufs[GpuBufferMemptrs].cpu)),
        &gIrq, 0u, 0u, 0u
    };
    if ((r = gFence.start(fenceCfg)) != kIOReturnSuccess) {
        snprintf(buf, sizeof(buf), "[nx-gpu] Stage-4B FAIL: fence.start rc=0x%x\n", (unsigned)r);
        gpuLog(buf);
        return false;
    }
    const NativeAdrenoRingWaiter waiter = {&gFence, A830Fence::ringWaiter, A830Fence::ringStamp};
    gRing.setWaiter(&waiter);

    IOReturn irqAttachRc = kIOReturnUnsupported;
    if (gpuIrqEn) {
        irqAttachRc = gIrq.attach(NX819J_GPU_IRQ_KGSL);
    }
    if (irqAttachRc != kIOReturnSuccess) {
        gIrq.fallBack();
    }

    gTimeIo = {};
    gTimeIo.cookie = &gCpWins;
    gTimeIo.read32 = [](void *c, uint32_t addr, uint32_t *val) -> int {
        *val = static_cast<CpWins *>(c)->gmu->r32(addr);
        return 0;
    };
    if ((r = gTimer.attach(&gTimeIo, NativeAdrenoTimeGmu)) != kIOReturnSuccess) {
        snprintf(buf, sizeof(buf), "[nx-gpu] Stage-4B FAIL: timer.attach rc=0x%x\n", (unsigned)r);
        gpuLog(buf);
        return false;
    }

    // 7. Quick fenced CP_MEM_WRITE self-test through NativeAdrenoRing + A830Fence!
    volatile uint32_t *scratch = reinterpret_cast<volatile uint32_t *>(const_cast<void *>(bufs[GpuBufferScratch].cpu));
    scratch[0] = 0xdeadbeefu;
    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t testWords[4] = {};
    (void)AdrenoPM4Type7(A8XX_PM4_CP_MEM_WRITE, 3u, &testWords[0]);
    testWords[1] = (uint32_t)GpuScratchIova;
    testWords[2] = (uint32_t)(GpuScratchIova >> 32);
    testWords[3] = 0x4e583236u; // "NX26"
    uint32_t testFence = 0;
    const uint64_t irqBefore = gIrq.fenceIrqs();
    r = gRing.submit(testWords, 4u, &testFence);
    IOReturn waitRc = (r == kIOReturnSuccess) ? gFence.waitNs(testFence, 250000000ULL) : r;
    __asm__ volatile("dsb sy" ::: "memory");
    const uint32_t scratchVal = scratch[0];
    const uint64_t irqAfter = gIrq.fenceIrqs();
    if (irqAttachRc == kIOReturnSuccess && irqAfter <= irqBefore) {
        gIrq.fallBack(); // ESPI 4460 did not deliver fence IRQ -> stay cleanly on polled mode
    }
    const bool irqLive = gIrq.attached() && !gIrq.off() && !gIrq.polled();
    uint64_t aoTicks = 0;
    (void)gTimer.read(&aoTicks);
    uint32_t fsr2[2] = {};
    uint64_t far2[2] = {};
    gSmmu.snapshot(fsr2, far2);
    snprintf(buf, sizeof(buf),
             "[nx-gpu] Stage-4B SELFTEST: sub=0x%x wait=0x%x fence=%u/%u val=%08x ao=%llu irq=%d(rc=%x,f=%llu) cb0_fsr=%08x\n",
             (unsigned)r, (unsigned)waitRc, testFence, gFence.completed(), scratchVal,
             (unsigned long long)aoTicks, irqLive ? 1 : 0, (unsigned)irqAttachRc,
             (unsigned long long)irqAfter, fsr2[0]);
    gpuLog(buf);
    if (waitRc != kIOReturnSuccess || scratchVal != 0x4e583236u) {
        return false;
    }

    // 7b. Live SM8975 hardware IO-coherence verification (V9a CPU->GPU snoop + V9b GPU->CPU snoop)
    //     Required so Turnip exposes VK_MEMORY_PROPERTY_HOST_CACHED_BIT | HOST_COHERENT_BIT for metal2vulkan-runtime!
    uint32_t v9aPass = 0u, v9bPass = 0u, effCoh = 0u;
    if (gpuCoh > 0u) {
        NativeAdrenoMemory cohPage;
        uint64_t cohHandle = 0;
        constexpr uint64_t kCohProbeIova = 0x00310000ULL;
        const unsigned oas = gGpuCtx.outputBits() ? gGpuCtx.outputBits() : 36u;
        if (cohPage.allocate(4096u, oas, true, 4096u) == kIOReturnSuccess &&
            gGpuCtx.vm()->map(&cohPage, 0u, kCohProbeIova, ArmSmmu4KRead | ArmSmmu4KWrite, 1u, 3u, &cohHandle) == kIOReturnSuccess) {
            volatile uint32_t *cohCpu = reinterpret_cast<volatile uint32_t *>(cohPage.mapping());
            // V9a: CPU writes 16 cache lines WITHOUT cache clean -> GPU reads via WB+IS into scratch+0x100
            for (uint32_t i = 0; i < 16u; ++i) {
                cohCpu[i * 16u] = 0x5a5a0000u | i;
                scratch[0x40u + i] = 0u;
            }
            __asm__ volatile("dsb ish" ::: "memory");
            uint32_t w9a[112] = {};
            size_t n9a = 0;
            (void)AdrenoPM4Type7(A8XX_PM4_CP_EVENT_WRITE7, 1u, &w9a[n9a++]);
            w9a[n9a++] = A8XX_EVENT_CACHE_INVALIDATE7;
            for (uint32_t i = 0; i < 16u; ++i) {
                const uint64_t sIova = kCohProbeIova + (uint64_t)i * 64ULL;
                const uint64_t dIova = GpuScratchIova + 0x100ULL + (uint64_t)i * 4ULL;
                (void)AdrenoPM4Type7(A8XX_PM4_CP_MEM_TO_MEM, 5u, &w9a[n9a++]);
                w9a[n9a++] = 0u;
                w9a[n9a++] = (uint32_t)dIova;
                w9a[n9a++] = (uint32_t)(dIova >> 32);
                w9a[n9a++] = (uint32_t)sIova;
                w9a[n9a++] = (uint32_t)(sIova >> 32);
            }
            (void)AdrenoPM4Type7(A8XX_PM4_CP_WAIT_MEM_WRITES, 0u, &w9a[n9a++]);
            uint32_t f9a = 0;
            if (gRing.submit(w9a, n9a, &f9a) == kIOReturnSuccess &&
                gFence.waitNs(f9a, 250000000ULL) == kIOReturnSuccess) {
                __asm__ volatile("dsb sy" ::: "memory");
                for (uint32_t i = 0; i < 16u; ++i) {
                    if (scratch[0x40u + i] == (0x5a5a0000u | i)) ++v9aPass;
                }
            }
            // V9b: CPU holds clean lines in D-cache -> GPU writes via WB+IS -> CPU reads WITHOUT invalidate
            for (uint32_t i = 0; i < 16u; ++i) cohCpu[i * 16u] = 0xb0b00000u | i;
            cleanDcacheRange(const_cast<const uint32_t *>(cohCpu), 1024u);
            uint32_t warm = 0;
            for (uint32_t i = 0; i < 16u; ++i) warm += cohCpu[i * 16u];
            (void)warm;
            uint32_t w9b[80] = {};
            size_t n9b = 0;
            for (uint32_t i = 0; i < 16u; ++i) {
                const uint64_t dIova = kCohProbeIova + (uint64_t)i * 64ULL;
                (void)AdrenoPM4Type7(A8XX_PM4_CP_MEM_WRITE, 3u, &w9b[n9b++]);
                w9b[n9b++] = (uint32_t)dIova;
                w9b[n9b++] = (uint32_t)(dIova >> 32);
                w9b[n9b++] = 0xb9b90000u | i;
            }
            (void)AdrenoPM4Type7(A8XX_PM4_CP_WAIT_MEM_WRITES, 0u, &w9b[n9b++]);
            uint32_t f9b = 0;
            if (gRing.submit(w9b, n9b, &f9b) == kIOReturnSuccess &&
                gFence.waitNs(f9b, 250000000ULL) == kIOReturnSuccess) {
                __asm__ volatile("dsb sy" ::: "memory");
                for (uint32_t i = 0; i < 16u; ++i) {
                    if (cohCpu[i * 16u] == (0xb9b90000u | i)) ++v9bPass;
                }
            }
            (void)gGpuCtx.vm()->unmap(cohHandle);
            (void)cohPage.release();
        }
    }
    if (gpuCoh >= 2u && v9aPass == 16u && v9bPass == 16u) effCoh = 2u;
    else if (gpuCoh >= 1u && v9aPass == 16u) effCoh = 1u;
    NativeAdrenoVm::setCoherence(effCoh);
    native_adreno_wc_enabled = (effCoh >= 2u) ? 0u : 1u;
    snprintf(buf, sizeof(buf), "[nx-gpu] Stage-4B COH: v9a=%u/16 v9b=%u/16 req=%u -> lvl=%u wc=%u\n",
             v9aPass, v9bPass, gpuCoh, effCoh, native_adreno_wc_enabled);
    gpuLog(buf);

    // 8. Build DeviceInfo + attach Submit + prepare AGXAccelerator + native_adreno_publish + registerService!
    gInfo = {};
    gInfo.chip_id = NX819J_GPU_CHIP_ID;
    gInfo.gmem_bytes = (uint32_t)GpuGmemBytes; // 18 MiB (0x1200000)
    gInfo.gmem_base = GpuGmemIova;
    gInfo.uche_trap_base = A830_UCHE_TRAP_ADDR;
    gInfo.va_start = GpuClientBase;
    const uint64_t apBytes = gGpuCtx.apertureBytes();
    gInfo.va_size = ((apBytes > 0x100000000ULL) ? 0x3FFFFE000ULL :
                     (apBytes > 0x80000000ULL) ? 0xFFFFE000ULL : 0x80000000ULL) - GpuClientBase;
    gInfo.highest_bank_bit = 16u;
    gInfo.ubwc_swizzle = A830_UBWC_SWIZZLE;
    gInfo.macrotile_mode = A830_UBWC_MACROTILE_MODE;
    gInfo.ubwc_version = NX819J_GPU_UBWC_MODE;
    gInfo.flags = NativeAdrenoDeviceClientIova | ((effCoh >= 2u) ? NativeAdrenoDeviceCachedCoherent : 0u);

    if ((r = gSubmit.attach(gGpuCtx.vm(), &gRing)) != kIOReturnSuccess) {
        snprintf(buf, sizeof(buf), "[nx-gpu] Stage-4B FAIL: submit.attach rc=0x%x\n", (unsigned)r);
        gpuLog(buf);
        return false;
    }

    // Prepare AGXAccelerator before publishing so nothing is exposed if IOGPUFamily fails
    const OSReturn kextRc = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily");
    const OSSymbol *esSym = OSSymbol::withCString("IOAcceleratorES");
    const OSMetaClass *parentMeta = esSym ? OSMetaClass::getMetaClassWithName(esSym) : nullptr;
    if (esSym) esSym->release();
    const uint32_t parentSz = parentMeta ? parentMeta->getClassSize() : 0u;
    void *modHandle = (kextRc == kOSReturnSuccess && parentSz == 136u) ? OSMetaClass::preModLoad(g_kernel_kmod_info.name) : nullptr;
    OSReturn postRc = kOSReturnError;
    if (modHandle) {
        native_adreno_accelerator_static_init();
        postRc = OSMetaClass::postModLoad(modHandle);
    }
    IOService *accel = (postRc == kOSReturnSuccess && native_adreno_accelerator_instance_size() == 136u)
                           ? native_adreno_accelerator_allocate()
                           : nullptr;
    if (!accel || !accel->init()) {
        if (accel) accel->release();
        snprintf(buf, sizeof(buf), "[nx-gpu] Stage-4B FAIL: AGXAccelerator prep kext=0x%x parent=%u post=0x%x\n",
                 (unsigned)kextRc, parentSz, (unsigned)postRc);
        gpuLog(buf);
        return false;
    }

    // Include SpringBoard alongside NativeAdrenoSandboxGrantList for zzw-native-adreno-sandbox-grant.patch!
    static char kGrantList[768];
    snprintf(kGrantList, sizeof(kGrantList), "%s,SpringBoard", NativeAdrenoSandboxGrantList);
    accel->setProperty("MetalPluginName", "NativeAdrenoMetal");
    accel->setProperty("MetalPluginClassName", "NativeAdrenoMetalDevice");
    accel->setProperty("NativeSandboxGrantProcess", kGrantList);
    accel->setProperty("NativeSandboxGrantAll", kOSBooleanTrue);

    gRingClock = {};
    gRingClock.now_us = [](void *) -> uint64_t { return nowUs(); };
    gRingClock.idle = [](void *) -> int { spinUs(50); return 0; };

    r = native_adreno_publish(gGpuCtx.vm(), &gSubmit, &gRing, &gRingClock, &gTimer, &gInfo,
                              gGpuCtx.inputBits(), gSmmu.outputBits());
    if (r != kIOReturnSuccess) {
        accel->release();
        snprintf(buf, sizeof(buf), "[nx-gpu] Stage-4B FAIL: native_adreno_publish rc=0x%x\n", (unsigned)r);
        gpuLog(buf);
        return false;
    }
    if (!accel->attach(IOService::getPlatform())) {
        accel->release();
        native_adreno_device_lost(A830ReasonPublish);
        gpuLog("[nx-gpu] Stage-4B FAIL: AGXAccelerator attach failed\n");
        return false;
    }
    accel->registerService();

    snprintf(buf, sizeof(buf),
             "[nx-gpu] Stage-4B PUBLISHED! AGXAccelerator + NativeAdrenoGpu LIVE (chip=%08x gmem=%uMiB va=%uGiB "
             "ubwc=%u addon=st%d/rc%d/f%d/w%d/s%d/e%d)\n",
             gInfo.chip_id, gInfo.gmem_bytes >> 20, (unsigned)(apBytes >> 30), gInfo.ubwc_version,
             native_gpu_addon_stage, native_gpu_addon_status, native_gpu_addon_files,
             native_gpu_addon_written, native_gpu_addon_same, native_gpu_addon_error);
    gpuLog(buf);

    // 9. Housekeeping & live Metal X-ray telemetry loop (keeps all MMIO windows alive & retires completed jobs)
    uint32_t prevOpens = 0xffffffffu, prevCalls = 0xffffffffu, prevSubs = 0xffffffffu, prevFsr = 0u, prevRowsSeq = 0u;
    for (uint32_t tick = 0;; ++tick) {
        IOSleep(1000u);
        native_adreno_retire_completed();
        gSmmu.poll();
        uint32_t fs[2] = {};
        uint64_t fa[2] = {};
        gSmmu.snapshot(fs, fa);
        const auto st = gSubmit.stats();
        const auto &d = native_adreno_metal_diag;
        const uint32_t rowsSeq = __atomic_load_n(&native_adreno_metal_rows_seq, __ATOMIC_ACQUIRE);
        const bool changed = (d.opens != prevOpens) || (d.calls != prevCalls) ||
                             (st.submissions != prevSubs) || (fs[0] != prevFsr) || (rowsSeq != prevRowsSeq);
        if (changed || (tick < 15u && (tick % 3u) == 0u) || (tick % 30u) == 0u) {
            prevOpens = d.opens;
            prevCalls = d.calls;
            prevSubs = st.submissions;
            prevFsr = fs[0];
            snprintf(buf, sizeof(buf),
                     "[nx-gpu] metal t=%us: addon=%d/%d opens=%u(g=%u,b=%u,c=%u) nr=%u calls=%u(ls=%u,rc=%x) "
                     "sub=%u/%u ngp=%u/%u/%u fsr=%08x/%llx rbbm=%08x | op='%s' st='%s' r1='%s' r2='%s'\n",
                     tick, native_gpu_addon_stage, native_gpu_addon_status,
                     d.opens, d.grants, d.bad, d.closes, d.name_reads, d.calls, d.last_selector, d.last_status,
                     st.submissions, st.completed, native_adreno_ngp_stats[0], native_adreno_ngp_stats[1],
                     native_adreno_ngp_stats[2], fs[0], (unsigned long long)fa[0], kgsl.r32(NX819J_RBBM_STATUS),
                     d.opener[0][0] ? d.opener[0] : "-", d.starter[0][0] ? d.starter[0] : "-",
                     d.report[0] ? d.report : "-", d.report2[0] ? d.report2 : "-");
            gpuLog(buf);
            if (rowsSeq != prevRowsSeq) {
                prevRowsSeq = rowsSeq;
                unsigned dumped = 0;
                for (unsigned ri = 0; ri < 48u && dumped < 8u; ++ri) {
                    if (native_adreno_metal_rows[ri][0]) {
                        snprintf(buf, sizeof(buf), "[nx-gpu] row[%u]: %.95s\n", ri, native_adreno_metal_rows[ri]);
                        gpuLog(buf);
                        ++dumped;
                    }
                }
            }
        }
    }
    return true;
}

void gpuBringupThread(void *arg, wait_result_t) {
    thread_set_thread_name(current_thread(), "nx819j-gpu");
    const uint32_t level = (uint32_t)(uintptr_t)arg;

    // Wait briefly so early UFS/display settle, while ensuring AGXAccelerator publishes BEFORE backboardd!
    IOSleep(500);

    char buf[256];
    snprintf(buf, sizeof(buf), "[nx-gpu] Stage-4A Adreno 850v2 (chipid=%08x, ubwc=%u) bring-up level=%u\n",
             NX819J_GPU_CHIP_ID, NX819J_GPU_UBWC_MODE, level);
    gpuLog(buf);

    // 0. System Performance Tuning (runs on every boot unless nx-perf=0):
    //    - Host DDR + CN0 bandwidth boost via RPMh DRV-2 (8.17 GB/s cool default; enough for UI/GPU)
    //    - SM8975 Oryon CPU frequency boost via pdp-scmi protocol 0x13 (45% cool default -> ~2.0 GHz)
    uint32_t perfEn = 1u;
    (void)PE_parse_boot_argn("nx-perf", &perfEn, sizeof(perfEn));
    if (perfEn) {
        int cn0Rc = -19, ddrRc = -19;
        (void)voteHostDdrAndCn0(8171875u, &cn0Rc, &ddrRc);
        snprintf(buf, sizeof(buf), "[nx-perf] host-ddr(8.17GB/s): cn0=%d ddr=%d\n", cn0Rc, ddrRc);
        gpuLog(buf);
        boostOryonCpuScmi();
    }

    // 1. Read QFPROM 9-bit gpu_speed_bin + CMD-DB GPU ARC/BCM tables
    GpuWin qfprom;
    uint32_t speedBin = 0xffffffffu;
    if (qfprom.open(NX819J_GPU_PA_QFPROM, NX819J_GPU_SZ_QFPROM)) {
        uint32_t w = qfprom.r32(NX819J_QFPROM_SPEEDBIN_WORD);
        speedBin = (w >> NX819J_QFPROM_SPEEDBIN_SH) & NX819J_QFPROM_SPEEDBIN_MSK;
    }
    snprintf(buf, sizeof(buf), "[nx-gpu] silicon: speedbin=0x%x fw_slot_flags=0x%x gmu_len=%u\n",
             speedBin, gNx819jGpuFwSlot.hdr.flags, gNx819jGpuFwSlot.hdr.gmu_len);
    gpuLog(buf);
    dumpCmdDbGpuTables();

    // Persistent MMIO windows (kept alive for the entire OS lifetime once GPU is published!)
    static GpuWin gcc, gpucc, gxclk;
    static GpuWin smmu, gmu, rscc, cxMisc, kgsl;
    if (!gcc.open(NX819J_GPU_PA_GCC, NX819J_GPU_SZ_GCC) ||
        !gpucc.open(NX819J_GPU_PA_GPUCC, NX819J_GPU_SZ_GPUCC)) {
        gpuLog("[nx-gpu] FAIL: could not map GCC or GPUCC\n");
        thread_terminate(current_thread());
        return;
    }
    uint32_t cfgAhbPre = gcc.r32(NX819J_GCC_GPU_CFG_AHB);
    bool cfgAhbOk = ((cfgAhbPre & 0x80000000u) == 0);
    if (!cfgAhbOk && level >= 2u) {
        cfgAhbOk = enableBranchVoted(gcc, NX819J_GCC_GPU_CFG_AHB);
    }
    if (level >= 2u) {
        (void)enableBranchVoted(gcc, NX819J_GCC_GPU_RSC_CORE);
    }
    if (!cfgAhbOk) {
        snprintf(buf, sizeof(buf), "[nx-gpu] clk-pre: gcc_cfg_ahb=%08x (GPUCC gated, skip)\n", cfgAhbPre);
        gpuLog(buf);
        thread_terminate(current_thread());
        return;
    }
    (void)gxclk.open(NX819J_GPU_PA_GXCLKCTL, NX819J_GPU_SZ_GXCLKCTL);

    if (level < 2u) {
        thread_terminate(current_thread());
        return;
    }

    // 3. Stage-4A-2b: Vote GMXC+MX+CX ARC via RPMh + deassert BCRs + CX/MXG GDSC + PLL0 (788 MHz) + RCGs + CBCRs
    uint32_t arcHlvl = 0;
    const int arcRc = voteGpuCxMxArc(&arcHlvl);

    // Deassert ALL GPUCC block resets (XO, GX, CX, GMU, CB, FAST_HUB, MXG)
    gpucc.clrBits(0x9000u, 1u); // GPU_CC_XO_BCR
    gpucc.clrBits(0x905cu, 1u); // GPU_CC_GX_BCR
    gpucc.clrBits(NX819J_GPUCC_CX_BCR, 1u);
    gpucc.clrBits(NX819J_GPUCC_GMU_BCR, 1u);
    gpucc.clrBits(0x93a0u, 1u); // GPU_CC_CB_BCR
    gpucc.clrBits(0x93e4u, 1u); // GPU_CC_FAST_HUB_BCR
    gpucc.clrBits(NX819J_GPUCC_MXG_BCR, 1u);
    IODelay(5);

    gcc.setBits(NX819J_GCC_GPLL0_VOTE, NX819J_GCC_GPU_GPLL0_BIT | NX819J_GCC_GPU_GPLL0_DIV_BIT);
    IODelay(20);
    bool gemnocOk = enableBranchVoted(gcc, NX819J_GCC_GPU_GEMNOC_GFX);
    bool gccSmmuOk = enableBranchVoted(gcc, NX819J_GCC_GPU_SMMU_VOTE);
    bool cxGdscOk = enableGdsc(gpucc, NX819J_GPUCC_CX_GDSCR, NX819J_GPUCC_CX_GDS_HW_CTRL);
    bool mxgGdscOk = enableGdsc(gpucc, NX819J_GPUCC_MXG_GDSCR, 0u);

    uint32_t pll0Mode = 0;
    bool pll0Ok = enableGpuCcPll0(gpucc, &pll0Mode);

    // HUB = GPLL0/3 (200 MHz: src=5, hid_div=5 -> 0x505), GMU = PLL0_OUT_MAIN (788 MHz: src=1, hid_div=1 -> 0x101)
    bool hubRcgOk = updateRcg(gpucc, NX819J_GPUCC_HUB_CMD_RCGR, NX819J_GPUCC_HUB_CFG_RCGR, (5u << 8) | 5u);
    uint32_t gmuCfg = pll0Ok ? ((1u << 8) | 1u) : 0u;
    bool gmuRcgOk = updateRcg(gpucc, NX819J_GPUCC_GMU_CMD_RCGR, NX819J_GPUCC_GMU_CFG_RCGR, gmuCfg);

    bool ahbOk = enableBranchVoted(gpucc, NX819J_GPUCC_AHB_CLK, true);
    bool mxgAhbOk = enableBranchVoted(gpucc, NX819J_GPUCC_MXG_AHB_CLK);
    bool gpuSmmuOk = enableBranchVoted(gpucc, NX819J_GPUCC_SMMU_VOTE_CLK);
    (void)enableBranchVoted(gpucc, NX819J_GPUCC_CXO_AON_CLK, true);
    (void)enableBranchVoted(gpucc, NX819J_GPUCC_CXO_CLK, true);
    (void)enableBranchVoted(gpucc, NX819J_GPUCC_RSCC_XO_AON, true);
    (void)enableBranchVoted(gpucc, NX819J_GPUCC_RSCC_HUB_AON, true);
    (void)enableBranchVoted(gpucc, NX819J_GPUCC_CB_CLK, true);
    (void)enableBranchVoted(gpucc, NX819J_GPUCC_MXG_XO_CLK, true);
    (void)enableBranchVoted(gpucc, NX819J_GPUCC_SLEEP_CLK, true);
    (void)enableBranchVoted(gpucc, 0x9070u); // GPU_CC_GX_ACCU_SHIFT_CLK
    (void)enableBranchVoted(gpucc, 0x9108u); // GPU_CC_DPM_CLK
    (void)enableBranchVoted(gpucc, 0x900cu); // GPU_CC_FREQ_MEASURE_CLK
    (void)enableBranchVoted(gpucc, NX819J_GPUCC_CX_ACCU_SHIFT);
    (void)enableBranchVoted(gpucc, NX819J_GPUCC_DEMET_CLK);
    bool hubAonOk = enableBranchVoted(gpucc, NX819J_GPUCC_HUB_AON_CLK);
    bool hubCxOk = enableBranchVoted(gpucc, NX819J_GPUCC_HUB_CX_INT_CLK);
    bool memnocOk = enableBranchVoted(gpucc, NX819J_GPUCC_MEMNOC_GFX_CLK);
    // Clear HW_CTL (bit 1) before enabling CX_GMU; also verify if forcing GMU_RCG ROOT_EN unlocks it
    gpucc.clrBits(NX819J_GPUCC_CX_GMU_CLK, 1u << 1);
    bool cxGmuOk = enableBranchVoted(gpucc, NX819J_GPUCC_CX_GMU_CLK);
    if (!cxGmuOk) {
        gpucc.setBits(NX819J_GPUCC_GMU_CMD_RCGR, 1u << 1);
        cxGmuOk = enableBranchVoted(gpucc, NX819J_GPUCC_CX_GMU_CLK);
    }

    snprintf(buf, sizeof(buf),
             "[nx-gpu] clk-post: arc=%d(%06x) cx=%d(%08x) mxg=%d(%08x/%08x) pll0=%d(%08x/%08x) "
             "grcg=%d(%08x/%08x) ahb=%d mahb=%d smmu=%d gmu=%d(%08x)\n",
             arcRc, arcHlvl, cxGdscOk, gpucc.r32(NX819J_GPUCC_CX_GDSCR),
             mxgGdscOk, gpucc.r32(NX819J_GPUCC_MXG_GDSCR), gpucc.r32(NX819J_GPUCC_MXG_GDSCR + 4u),
             pll0Ok, pll0Mode, gpucc.r32(NX819J_GPUCC_PLL0_USER_CTL),
             gmuRcgOk, gpucc.r32(NX819J_GPUCC_GMU_CMD_RCGR), gpucc.r32(NX819J_GPUCC_GMU_CFG_RCGR),
             ahbOk, mxgAhbOk, gpuSmmuOk, cxGmuOk, gpucc.r32(NX819J_GPUCC_CX_GMU_CLK));
    gpuLog(buf);
    (void)gemnocOk; (void)gccSmmuOk; (void)hubAonOk; (void)hubRcgOk; (void)hubCxOk; (void)memnocOk;

    // 4. GPU SMMU v500 read-only inventory
    uint32_t smmuIdr1 = 0;
    bool smmuReady = false;
    if (cxGdscOk && gpuSmmuOk && smmu.open(NX819J_GPU_PA_SMMU, NX819J_GPU_SZ_SMMU)) {
        uint32_t scr0 = smmu.r32(0x000);
        uint32_t idr0 = smmu.r32(0x020);
        smmuIdr1 = smmu.r32(0x024);
        uint32_t idr2 = smmu.r32(0x028);
        uint32_t numSmrg = idr0 & 0xffu;
        uint32_t numCb = smmuIdr1 & 0xffu;
        uint32_t validSmrMask = 0;
        for (uint32_t i = 0; i < numSmrg && i < 16u; ++i) {
            if (smmu.r32(0x800u + 4u * i) & 0x80000000u) validSmrMask |= (1u << i);
        }
        smmuReady = true;
        snprintf(buf, sizeof(buf),
                 "[nx-gpu] smmu-v500: scr0=%08x idr0=%08x idr1=%08x idr2=%08x smrg=%u cb=%u active_smr=%04x\n",
                 scr0, idr0, smmuIdr1, idr2, numSmrg, numCb, validSmrMask);
        gpuLog(buf);
    }

    // 5. GMU + RSCC + CX_MISC live register readback
    bool gmuMapped = false;
    if (cxGdscOk && ahbOk && cxGmuOk &&
        gmu.open(NX819J_GPU_PA_GMU, NX819J_GPU_SZ_GMU) &&
        rscc.open(NX819J_GPU_PA_RSCC, NX819J_GPU_SZ_RSCC) &&
        cxMisc.open(NX819J_GPU_PA_CX_MISC, NX819J_GPU_SZ_CX_MISC) &&
        kgsl.open(NX819J_GPU_PA_KGSL, NX819J_GPU_SZ_KGSL)) {
        gmuMapped = true;
        uint32_t sysrst = gmu.r32(NX819J_GMU_CM3_SYSRESET);
        uint32_t fwRes = gmu.r32(NX819J_GMU_FW_INIT_RESULT);
        uint32_t hfiSt = gmu.r32(NX819J_GMU_HFI_CTRL_STATUS);
        uint32_t gfxSt = gmu.r32(NX819J_GMU_GFX_PWR_CLK_STS);
        uint32_t rpmhSt = gmu.r32(NX819J_GMU_RPMH_PWR_STATE);
        uint32_t aoIrq = gmu.r32(NX819J_GMU_AO_HOST_INTR_STS);
        uint32_t gen11 = gmu.r32(NX819J_GMU_GENERAL_11);
        uint32_t rscSt0 = rscc.r32(NX819J_RSCC_STATUS0_DRV0);
        uint32_t rsccBusy = rscc.r32(NX819J_RSCC_SEQ_BUSY_DRV0);
        uint32_t gxGdsc = gxclk.base ? gxclk.r32(NX819J_GXCLKCTL_GX_GDSCR) : 0u;
        uint32_t swFuse = cxMisc.r32(NX819J_CX_MISC_SW_FUSE_VAL);
        snprintf(buf, sizeof(buf),
                 "[nx-gpu] gmu-pre: sysrst=%08x fw_res=%08x hfi=%08x gfx_pwr=%08x rpmh=%08x "
                 "ao_irq=%08x gen11=%08x rsc0=%08x rscc=%08x gx_gdsc=%08x fuse=%08x\n",
                 sysrst, fwRes, hfiSt, gfxSt, rpmhSt, aoIrq, gen11, rscSt0, rsccBusy, gxGdsc, swFuse);
        gpuLog(buf);
    }

    // 6. Verify GICv3.1 ESPI attach on HFI (4464) & GMU (4465)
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

    // 7. Stage-4A-3/4 (nx-gpu>=3): Optional SCM GPU_INIT_REGS (level>=4; Host CN0/DDR already voted in step 0),
    //    then SMMU CB2 + gen81100_gmu.bin load + CM3 cold start + HFI init, then Stage-4A-4 HFI M1..M9 + OOB_GPU + GX ON!
    if (level >= 3u && smmuReady && gmuMapped) {
        if (level >= 4u) {
            uint32_t scmCalls = 0;
            const int64_t scmRc = scmGpuInitRegs(0x9u, &scmCalls);
            snprintf(buf, sizeof(buf), "[nx-gpu] Stage-4A-4 pre: scm_init_regs=%lld(calls=%u)\n",
                     (long long)scmRc, scmCalls);
            gpuLog(buf);
        }
        const bool gmuOk = runStage4a3GmuColdStart(smmu, smmuIdr1, gmu, rscc, kgsl);
        if (level >= 4u && gmuOk) {
            const bool gxOk = runStage4a4HfiAndGxOn(gmu, rscc, gxclk, kgsl, cxMisc);
            if (level >= 6u && gxOk) {
                (void)runStage4bAdreno850Publish(smmu, kgsl, gmu, cxMisc);
            } else if (level == 5u && gxOk) {
                (void)runStage4a5CpAndZap(smmu, smmuIdr1, kgsl, gmu, false);
            }
        }
    }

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
