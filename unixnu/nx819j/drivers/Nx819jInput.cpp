// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 XingChenRS <https://github.com/XingChenRS>
// NX819J (RedMagic 12, SM8975) Stage-3 Input & Hardware Bring-Up (R14):
//   1. Physical Side Buttons published via runtime-adopted IOHIDDevice (Consumer Control):
//      - SPMI v8 observer (0x0c400000 / 0x0c403000 / 0x0c4c0000) -> pon_hlos@1300 (PPID 0x013):
//          * bit 7 (kpdpwr / RedMagic Power-Home key) -> Power (0x30)
//          * bit 6 (resin  / RedMagic Vol- key)       -> Volume Decrement (0xea)
//      - TLMM gpio101 (active-low)                    -> Volume Increment (0xe9)
//   2. Synaptics TCM SPI19 Touchscreen (spi19@0x01a80000, qupv3_4@0x01ac0000):
//      - Powers on L4B_E0 (1.8V VDD) and L14B_E0 (3.2V AVDD) via apps_rsc DRV-2 RPMh AMC TCS
//      - Loads SM8975 QUPv3 v5.0 SPI SE microcode from Nx819jQupSpiFw.h if FW_REVISION_RO == 0
//      - Configures TLMM gpio48..51 (func_sel=1), resets gpio66 (20ms low / 220ms high), reads IRQ gpio158
//      - Drives Synaptics TouchComm (TCM v1/v2) via QcomGeniSpi FIFO PIO -> 10-finger IOHIDDevice
//        with Touch Valid (0x47) = 1.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "GeniSpi.h"
#include "Nx819jHidDevice.h"
#include "Nx819jQupSpiFw.h"
#include "Nx819jRpmh.h"
#include "Nx819jS3910.h"

extern "C" void nx819j_ramoops_tail_puts(const char *s);
extern "C" IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                                      uint32_t *readback, uint64_t *router);
extern "C" IOReturn armcpu_spi_mask(uint32_t intid, bool masked);

// spi19 touch controller, GICv3.1 ESPI 920. INTID = 4096 + ESPI.
// The line is level-low while a report is queued. Mask in the ISR so EOIR
// cannot re-enter until the touch thread has drained GPIO 158.
constexpr uint32_t kNxTouchIrq = 4096u + 920u;
static volatile uint32_t gTouchKick;

static void touchIrq(void *) {
    (void)armcpu_spi_mask(kNxTouchIrq, true);
    __atomic_add_fetch(&gTouchKick, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gTouchKick);
}

namespace {

// Proven UniXNU/PaganiInput Report 1 (Boot Keyboard) + Report 2 (Consumer Control + Telephony Ring Select):
//   bit0=Menu/Home (0x0c/0x40), bit1=Power (0x0c/0x30), bit2=Vol+ (0x0c/0xe9), bit3=Vol- (0x0c/0xea),
//   bit4=Telephony Ring Select (0x0b/0x2e, 1=ring).
static const uint8_t kButtonsDescriptor[] = {
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x01,
    0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x75, 0x08, 0x95, 0x01, 0x81, 0x03,
    0x19, 0x00, 0x29, 0x65, 0x15, 0x00, 0x25, 0x65,
    0x75, 0x08, 0x95, 0x06, 0x81, 0x00,
    0x85, 0x02, 0x05, 0x0c, 0x09, 0x40, 0x09, 0x30, 0x09, 0xe9, 0x09, 0xea, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x04, 0x81, 0x02,
    0x05, 0x0b, 0x09, 0x2e, 0x95, 0x01, 0x81, 0x02,
    0x75, 0x03, 0x81, 0x03, 0xc0
};

// Proven UniXNU/PaganiInput Report 3: 10-finger Touch Screen with Touch Valid (0x47) = 1.
#define NX_FINGER_DESC \
    0x09, 0x22, 0xa1, 0x02, 0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02, \
    0x09, 0x47, 0x81, 0x02, 0x75, 0x06, 0x95, 0x01, 0x81, 0x03, \
    0x09, 0x51, 0x75, 0x08, 0x95, 0x01, 0x15, 0x00, 0x25, 0x09, 0x81, 0x02, \
    0x05, 0x01, 0x09, 0x30, 0x15, 0x00, 0x26, 0xff, 0x7f, 0x75, 0x10, 0x95, 0x01, 0x81, 0x02, \
    0x09, 0x31, 0x81, 0x02, 0x05, 0x0d, 0xc0,

static const uint8_t kTouchDescriptor[] = {
    0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01, 0x85, 0x03,
    NX_FINGER_DESC NX_FINGER_DESC NX_FINGER_DESC NX_FINGER_DESC NX_FINGER_DESC
    NX_FINGER_DESC NX_FINGER_DESC NX_FINGER_DESC NX_FINGER_DESC NX_FINGER_DESC
    0x09, 0x54, 0x75, 0x08, 0x95, 0x01, 0x15, 0x00, 0x25, 0x0a, 0x81, 0x02, 0xc0
};

struct MmioWin {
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
    void close() {
        if (map) { map->release(); map = nullptr; }
        if (mem) { mem->release(); mem = nullptr; }
        base = nullptr;
    }
    ~MmioWin() { close(); }
};

void logBoth(const char *msg) {
    printf("%s", msg);
    nx819j_ramoops_tail_puts(msg);
}

uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ull;
}

// True hardware non-blocking microsecond spin via 19.2 MHz ARM generic timer (cntpct_el0).
// CRITICAL on XNU: IODelay(1..2) calls delay_for_interval() which BLOCKS on a coalesced timer
// (5-30ms per call!) when ml_delay_should_spin is false — turning a 36us SPI touch DMA transfer
// into a 30ms stall! spinUs() finishes in exact microseconds with zero scheduler jitter.
static inline void spinUs(unsigned us) {
    if (!us) return;
    uint64_t t0 = 0, t1 = 0;
    const uint64_t ticks = ((uint64_t)us * 192ull + 9ull) / 10ull; // 19.2 MHz cntpct_el0
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(t0));
    do {
        __asm__ volatile("yield\n\tmrs %0, cntpct_el0" : "=r"(t1));
    } while ((t1 - t0) < ticks);
}

static inline uint64_t nowUs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000ull;
}

// Precise zero-coalescing sleep for high-rate touch sampling (avoids XNU IOSleep 10-30ms coalescing jitter
// that destroys UIScrollView fling inertia and causes low touch sampling rate).
void preciseSleepUs(uint64_t us) {
    uint64_t delta = 0;
    nanoseconds_to_absolutetime(us * 1000ull, &delta);
    clock_delay_until(mach_absolute_time() + delta);
}

// Read-only SPMI v8 PMIC Arbiter observer for SM8975 (qcom,hawi-spmi-pmic-arb @ 0x0c400000).
// Verified against Linux drivers/spmi/spmi-pmic-arb.c (pmic_arb_v8):
//   chnl_map = 0x0c403000 (0x8000): entry[apid] bits[12:0] = ppid ((sid << 8) | pid)
//   obsrvr   = 0x0c4c0000 (0x400000): ee=0 offset = 0x20 * apid
//     +0x00 CMD:    (PMIC_ARB_OP_EXT_READL=1 << 27) | ((reg & 0xff) << 4) | (bc=0)
//     +0x08 STATUS: bit0=DONE, bits[4:1]=errors
//     +0x18 RDATA0: read byte in bits[7:0]
struct SpmiV8Pon {
    MmioWin obsrvr;
    int32_t ponApid = -1;

    bool readByte(uint16_t apid, uint8_t reg, uint8_t *out) const {
        if (!obsrvr.base || !out) return false;
        const uint64_t off = (uint64_t)apid * 0x20ULL;
        const uint32_t cmd = (1u << 27) | ((uint32_t)reg << 4) | 0u;
        obsrvr.w32(off + 0x00ULL, cmd);
        for (unsigned i = 0; i < 400u; ++i) {
            const uint32_t st = obsrvr.r32(off + 0x08ULL);
            if (st & 1u) {
                if (st & 0x1eu) return false;
                *out = (uint8_t)(obsrvr.r32(off + 0x18ULL) & 0xffu);
                return true;
            }
            spinUs(2u);
        }
        return false;
    }

    bool init() {
        char buf[192];
        MmioWin core, chnl;
        if (!core.open(0x0c400000ULL, 0x3000ULL) ||
            !chnl.open(0x0c403000ULL, 0x8000ULL) ||
            !obsrvr.open(0x0c4c0000ULL, 0x40000ULL)) {
            logBoth("[nx-hid] spmi-v8 map FAILED\n");
            return false;
        }
        const uint32_t ver = core.r32(0x00u);
        // Locate pon_hlos@1300 (SID=0, PID=0x13 -> PPID=0x013) in APID map
        for (uint16_t apid = 0; apid < 2048u; ++apid) {
            const uint32_t val = chnl.r32((uint64_t)apid * 4ULL);
            if (!val) continue;
            const uint16_t ppid = (uint16_t)(val & 0x1fffu);
            if (ppid != 0x013u) continue;
            uint8_t ptype = 0, psub = 0, rt = 0;
            if (readByte(apid, 0x04u, &ptype) && readByte(apid, 0x05u, &psub) &&
                readByte(apid, 0x10u, &rt)) {
                snprintf(buf, sizeof(buf),
                         "[nx-hid] spmi-v8 pon probe: ver=%08x apid=%u raw=%08x type=%02x sub=%02x rt=%02x\n",
                         ver, apid, val, ptype, psub, rt);
                logBoth(buf);
                if ((ptype == 0x01u && psub == 0x09u) || ptype == 0x08u) { // PMK8550/8850 PON_GEN3_HLOS (01/09) or PON_GEN1 (08)
                    ponApid = (int32_t)apid;
                    return true;
                }
            }
        }
        snprintf(buf, sizeof(buf), "[nx-hid] spmi-v8 pon_hlos(PPID 0x013) NOT found (ver=%08x)\n", ver);
        logBoth(buf);
        return false;
    }

    bool pollKeys(bool *pwrDown, bool *volDnDown) const {
        if (ponApid < 0) return false;
        uint8_t rt = 0;
        if (!readByte((uint16_t)ponApid, 0x10u, &rt)) return false;
        // Linux pm8941-pwrkey.c (qcom,pmk8350-pwrkey / resin):
        //   PON_GEN3_KPDPWR_N_SET = BIT(7) (0x80)
        //   PON_GEN3_RESIN_N_SET  = BIT(6) (0x40)
        *pwrDown = (rt & 0x80u) != 0u;
        *volDnDown = (rt & 0x40u) != 0u;
        return true;
    }
};

bool enableTouchPowerRails() {
    char buf[256];
    uint32_t addr4 = 0, addr14 = 0;
    Nx819jRpmhResult r4 = {}, r14 = {};

    // Verified from images/vendor_boot_a.img DTB[0] & dtbo_a.img @ 0x9e8736:
    //   synaptics_tcm@0: vdd-supply = L4B_E0 (1.8V), avdd-supply = L14B_E0 (3.2V), power-delay-ms = 200
    int rc4 = nx819j_rpmh_vrm_enable("L4B_E0", 1800u, NX819J_PMIC_LDO_MODE_HPM, &addr4, &r4);
    int rc14 = nx819j_rpmh_vrm_enable("L14B_E0", 3200u, NX819J_PMIC_LDO_MODE_HPM, &addr14, &r14);

    snprintf(buf, sizeof(buf),
             "[nx-touch] rpmh rails: L4B_E0(1.8V) addr=%x rc=%d tcs=%u p=%u st=%u cs=%x/%x/%x | "
             "L14B_E0(3.2V) addr=%x rc=%d tcs=%u p=%u st=%u cs=%x/%x/%x\n",
             addr4, rc4, r4.tcs, r4.polls, r4.step, r4.cmd_sts[0], r4.cmd_sts[1], r4.cmd_sts[2],
             addr14, rc14, r14.tcs, r14.polls, r14.step, r14.cmd_sts[0], r14.cmd_sts[1], r14.cmd_sts[2]);
    logBoth(buf);

    if (rc4 == 0 || rc14 == 0) {
        IOSleep(200); // synaptics,power-delay-ms = 0xc8 (200 ms)
    }
    return (rc4 == 0 && rc14 == 0);
}

// Program SM8975 QUPv3 v5.0 SPI SE microcode into spi19@0x01a80000 (exact Linux geni_load_se_fw sequence).
bool loadGeniSpiFirmware(const MmioWin &wrap, const MmioWin &se) {
    char buf[192];
    const uint32_t fwBefore = se.r32(GENI_FW_REVISION_RO);
    if (((fwBefore >> 8) & 0xffu) == GENI_PROTO_SPI) {
        return true;
    }

    // QUPv3 common wrapper CGC / priority setup
    wrap.w32(0x120, wrap.r32(0x120) | 1u); // QUPV3_COMMON_CFG: FAST_SWITCH_TO_HIGH_DISABLE
    wrap.w32(0x118, wrap.r32(0x118) | 1u); // QUPV3_SE_AHB_M_CFG: AHB_M_CLK_CGC_ON
    wrap.w32(0x21c, wrap.r32(0x21c) | 1u); // QUPV3_COMMON_CGC_CTRL: COMMON_CSR_SLV_CLK_CGC_ON

    // Disable outputs & ungate program RAM clocks
    se.w32(GENI_OUTPUT_CTRL, 0u);
    se.w32(SE_GENI_CGC_CTRL, se.r32(SE_GENI_CGC_CTRL) | (1u << 8) | (1u << 9));
    se.w32(0x2000, 0u); // SE_GENI_CLK_CTRL
    se.w32(SE_GENI_CGC_CTRL, se.r32(SE_GENI_CGC_CTRL) & ~((1u << 8) | (1u << 9)));

    // Enable DMA CSR/TX/RX CGCs + default SE CGC
    se.w32(SE_DMA_GENERAL_CFG, se.r32(SE_DMA_GENERAL_CFG) | 0x0fu);
    se.w32(SE_GENI_CGC_CTRL, 0x7fu);

    // CFG revision + 69 primitive CFG registers (SE_GENI_CFG_REG0 = 0x100)
    se.w32(0x00, kNx819jQupSpiCfgVer);
    se.w32(0x04, kNx819jQupSpiCfgVer);
    for (unsigned i = 0; i < kNx819jQupSpiCfgCount; ++i) {
        se.w32(0x100u + (uint64_t)kNx819jQupSpiCfgIdx[i] * 4u, kNx819jQupSpiCfgVal[i]);
    }

    // Watermark + outputs + FIFO mode
    const uint32_t hw0 = se.r32(SE_HW_PARAM_0);
    const uint32_t rxDepth = (hw0 >> 16) & 0xffu;
    if (rxDepth >= 4) {
        se.w32(SE_GENI_RX_RFR_WATERMARK_REG, rxDepth - 2u);
    }
    se.w32(GENI_OUTPUT_CTRL, se.r32(GENI_OUTPUT_CTRL) | 0x7fu);
    se.w32(SE_GENI_DMA_MODE_EN, se.r32(SE_GENI_DMA_MODE_EN) & ~1u);
    se.w32(SE_IRQ_EN, 0x0fu);
    se.w32(SE_GSI_EVENT_EN, 0u);

    // Write FW revision (proto=1, ver=0x10)
    const uint32_t fwRev = (((uint32_t)kNx819jQupSpiProto & 0xffu) << 8) | (kNx819jQupSpiFwVer & 0xffu);
    se.w32(0x1000, fwRev);
    se.w32(0x1004, fwRev);

    // Write 447 microcode instructions into SE_GENI_CFG_RAMN (0x1010)
    for (unsigned i = 0; i < kNx819jQupSpiFwCount; ++i) {
        se.w32(0x1010u + (uint64_t)i * 4u, kNx819jQupSpiFwWords[i]);
    }

    // Force default pads + finalize RAM programming & select serial clock
    se.w32(GENI_FORCE_DEFAULT_REG, 1u);
    se.w32(SE_GENI_CGC_CTRL, se.r32(SE_GENI_CGC_CTRL) | (1u << 8) | (1u << 9));
    se.w32(0x2000, se.r32(0x2000) | 1u);
    se.w32(SE_GENI_CGC_CTRL, se.r32(SE_GENI_CGC_CTRL) & ~((1u << 8) | (1u << 9)));

    // Enable DMA IF + clear FIFO_IF_DISABLE so FIFO PIO works
    se.w32(0x2004, se.r32(0x2004) | 1u);
    se.w32(0x2008, se.r32(0x2008) & ~1u);

    const uint32_t fwAfter = se.r32(GENI_FW_REVISION_RO);
    const uint32_t ifDis = se.r32(GENI_IF_DISABLE_RO);
    const uint32_t qupVer = wrap.r32(QUPV3_HW_VER_REG);
    snprintf(buf, sizeof(buf),
             "[nx-touch] spi19 fw-load: before=%08x after=%08x ifdis=%08x hw0=%08x qup=%08x\n",
             fwBefore, fwAfter, ifDis, hw0, qupVer);
    logBoth(buf);
    return ((fwAfter >> 8) & 0xffu) == GENI_PROTO_SPI;
}

struct SpiCtx {
    MmioWin *wrap;
    MmioWin *se;
    IOBufferMemoryDescriptor *dmaMd;
    struct geni_spi spi;
};

void dmaClean(void *, void *addr, size_t len) {
    uintptr_t p = (uintptr_t)addr & ~63ULL;
    uintptr_t end = (uintptr_t)addr + len;
    for (; p < end; p += 64u) __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}
void dmaCleanInval(void *, void *addr, size_t len) {
    uintptr_t p = (uintptr_t)addr & ~63ULL;
    uintptr_t end = (uintptr_t)addr + len;
    for (; p < end; p += 64u) __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}
void dmaInval(void *, void *addr, size_t len) {
    dmaCleanInval(nullptr, addr, len);
}

// Configure SM8975 apps_smmu@0x02e00000 VA64 bypass for geniqup@1ac0000 (SID = 291 / 0x0123)
// and allocate 8 KiB physically contiguous TX/RX DMA pages (matching PaganiInput.cpp:126-156).
bool setupTouchDma(SpiCtx *sc) {
    char buf[256];
    constexpr size_t kPage = 4096u;
    constexpr uint16_t kQup4Sid = 0x0123u; // 291 from vendor_boot_a.img DTB[0] geniqup@1ac0000 iommus

    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task,
        (IOOptionBits)(kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone),
        2u * kPage, kPage);
    if (!md) {
        logBoth("[nx-touch] dma alloc FAILED\n");
        return false;
    }
    IOByteCount contig = 0;
    const uint64_t pa = md->getPhysicalSegment(0, &contig, kIOMemoryMapperNone);
    uint8_t *va = static_cast<uint8_t *>(md->getBytesNoCopy());
    if (!va || !pa || (pa & (kPage - 1u)) || contig < 2u * kPage) {
        md->release();
        logBoth("[nx-touch] dma phys seg FAILED\n");
        return false;
    }
    memset(va, 0, 2u * kPage);
    dmaCleanInval(nullptr, va, 2u * kPage);

    MmioWin smmu;
    if (!smmu.open(0x02e00000ULL, 0x00100000ULL)) {
        md->release();
        logBoth("[nx-touch] apps_smmu map FAILED\n");
        return false;
    }
    const uint32_t idr0 = smmu.r32(0x20u);
    const uint32_t idr1 = smmu.r32(0x24u);
    uint32_t smrgCnt = idr0 & 0xffu;
    if (smrgCnt > 128u) smrgCnt = 128u;
    const uint32_t banks = idr1 & 0xffu;
    const uint32_t pages = 1u << (((idr1 >> 28) & 7u) + 1u);

    int32_t existSlot = -1;
    uint32_t existBank = 0;
    int32_t freeSlot = -1;
    uint8_t bankUsed[128] = {};
    for (uint32_t i = 0; i < smrgCnt; ++i) {
        const uint32_t smr = smmu.r32(0x800u + 4u * i);
        if (!(smr & 0x80000000u)) {
            if (freeSlot < 0) freeSlot = (int32_t)i;
            continue;
        }
        const uint32_t s2cr = smmu.r32(0xc00u + 4u * i);
        const uint32_t b = s2cr & 0xffu;
        if (((s2cr >> 16) & 3u) == 0u && b < 128u) bankUsed[b] = 1;
        const uint32_t mask = (smr >> 16) & 0x7fffu;
        if (((smr ^ kQup4Sid) & 0xffffu & ~mask) == 0u) {
            existSlot = (int32_t)i;
            existBank = b;
        }
    }

    bool ok = false;
    uint32_t chosenSlot = 0, chosenBank = 0;
    if (existSlot >= 0) {
        chosenSlot = (uint32_t)existSlot;
        chosenBank = existBank;
        const uint32_t sctlr = smmu.r32((pages + chosenBank) * 0x1000u);
        ok = ((sctlr & 1u) == 0u);
        snprintf(buf, sizeof(buf),
                 "[nx-touch] dma smmu reuse: sid=0x%x slot=%u bank=%u sctlr=%08x pa=%llx ok=%d\n",
                 kQup4Sid, chosenSlot, chosenBank, sctlr, (unsigned long long)pa, ok);
        logBoth(buf);
    } else if (freeSlot >= 0) {
        chosenSlot = (uint32_t)freeSlot;
        for (int32_t b = (int32_t)banks - 1; b >= 3; --b) {
            if (bankUsed[b]) continue;
            const uint32_t cbOff = (pages + (uint32_t)b) * 0x1000u;
            if (smmu.r32(cbOff) & 1u) continue;
            // Program VA64 Stage-1 bypass on bank b and verify readback (Gunyah EL2 safe probe)
            smmu.w32(0x1800u + 4u * (uint32_t)b, 1u);
            smmu.w32(0x1000u + 4u * (uint32_t)b, 0x00010000u);
            smmu.w32(cbOff, 0u);
            if ((smmu.r32(0x1800u + 4u * (uint32_t)b) & 1u) != 1u ||
                smmu.r32(0x1000u + 4u * (uint32_t)b) != 0x00010000u) {
                continue;
            }
            smmu.w32(0xc00u + 4u * chosenSlot, (uint32_t)b);
            smmu.w32(0x800u + 4u * chosenSlot, 0x80000000u | kQup4Sid);
            if (smmu.r32(0x800u + 4u * chosenSlot) == (0x80000000u | kQup4Sid)) {
                chosenBank = (uint32_t)b;
                ok = true;
                break;
            }
        }
        snprintf(buf, sizeof(buf),
                 "[nx-touch] dma smmu prog: sid=0x%x slot=%u bank=%u smr=%08x s2cr=%08x pa=%llx ok=%d\n",
                 kQup4Sid, chosenSlot, chosenBank,
                 smmu.r32(0x800u + 4u * chosenSlot), smmu.r32(0xc00u + 4u * chosenSlot),
                 (unsigned long long)pa, ok);
        logBoth(buf);
    }

    if (!ok) {
        md->release();
        return false;
    }

    // Sync SMMU TLBs
    smmu.w32(0x68u, 0xffffffffu); // TLBIALLNSNH
    smmu.w32(0x70u, 0xffffffffu); // sTLBGSYNC
    for (unsigned p = 0; p < 10000u; ++p) {
        if ((smmu.r32(0x74u) & 1u) == 0u) break;
        spinUs(1u);
    }

    sc->dmaMd = md;
    sc->spi.use_dma = 1;
    sc->spi.poll_only = 2; // Keep SE_IRQ_EN active so SE_DMA_TX/RX_IRQ_STAT updates for polling
    sc->spi.dma = {nullptr, dmaClean, dmaCleanInval, dmaInval, va, va + kPage, pa, pa + kPage, kPage};
    return true;
}

uint32_t geniSeRd(void *ctx, uint32_t reg) { return static_cast<MmioWin *>(ctx)->r32(reg); }
void geniSeWr(void *ctx, uint32_t reg, uint32_t val) { static_cast<MmioWin *>(ctx)->w32(reg, val); }
void geniDelayUs(void *, unsigned us) { spinUs(us); }

int s3910SpiRead(void *ctx, uint8_t *buf, size_t len) {
    auto *sc = static_cast<SpiCtx *>(ctx);
    if (!buf || !len) return -22;
    // Synaptics TCM SPI requires full-duplex 0xFF clocked on MOSI during reads (verified in PaganiInput.cpp:118).
    uint8_t dummy[S3910_PAYLOAD_MAX + 8];
    if (len > sizeof(dummy)) return -90;
    memset(dummy, 0xff, len);
    return geni_spi_transfer(&sc->spi, dummy, buf, len, 0);
}
int s3910SpiWrite(void *ctx, const uint8_t *buf, size_t len) {
    auto *sc = static_cast<SpiCtx *>(ctx);
    return geni_spi_transfer(&sc->spi, buf, nullptr, len, 0);
}
void s3910SleepMs(void *, unsigned ms) {
    if (ms) IOSleep(ms);
}

bool enableSpi19Clocks() {
    MmioWin gcc;
    if (!gcc.open(0x00100000ULL, 0x000b0000ULL)) return false;

    // Ensure wrap4_s0 RCG (0xa9014/0xa9018) is sourced from 19.2 MHz XO (cfg=0, update=1)
    gcc.w32(0xa9018, 0x00000000u);
    gcc.w32(0xa9014, 0x00000001u);
    for (int i = 0; i < 50; ++i) {
        if ((gcc.r32(0xa9014) & 1u) == 0) break;
        IODelay(20);
    }

    // Vote all 5 wrap4 + s0 clocks ON (bits 22..26 at 0x52018)
    uint32_t v = gcc.r32(0x52018);
    if ((v & (0x1fu << 22)) != (0x1fu << 22)) {
        gcc.w32(0x52018, v | (0x1fu << 22));
    }
    for (int i = 0; i < 100; ++i) {
        uint32_t halted = (gcc.r32(0x23548) | gcc.r32(0x2354c) | gcc.r32(0x23550) |
                           gcc.r32(0x23564) | gcc.r32(0xa9004)) & 0x80000000u;
        if (!halted) return true;
        IODelay(100);
    }
    return false;
}

void configureTouchPinsAndReset(const MmioWin &tlmm, uint32_t *outIrqPre, uint32_t *outIrqMid, uint32_t *outIrqPost) {
    // CRITICAL SM8975 (pinctrl-art.ko + pinctrl-msm.ko) TLMM rule:
    //   BIT(11) = EGPIO_PRESENT (RO), BIT(12) = EGPIO_ENABLE (1 = APPS TLMM owns pin, 0 = remote eGPIO!).
    // Overwriting TLMM_GPIO_CFG with 0 in bits [31:10] hands gpio48..51/66/158 away from APPS TLMM!
    auto cfgPin = [&](unsigned g, uint32_t low10) {
        const uint32_t old = tlmm.r32((uint64_t)g * 0x1000ULL + 0x00ULL);
        uint32_t val = (old & ~0x3ffu) | (low10 & 0x3ffu);
        if (old & (1u << 11)) {
            val |= (1u << 12); // EGPIO_ENABLE = 1 -> keep pin routed to APPS TLMM
        }
        tlmm.w32((uint64_t)g * 0x1000ULL + 0x00ULL, val);
    };
    auto setOut = [&](unsigned g, uint32_t hi) {
        tlmm.w32((uint64_t)g * 0x1000ULL + 0x04ULL, hi ? 2u : 0u);
    };

    const uint32_t pre48 = tlmm.r32(48ULL * 0x1000ULL);
    const uint32_t pre66 = tlmm.r32(66ULL * 0x1000ULL);
    const uint32_t pre158 = tlmm.r32(158ULL * 0x1000ULL);

    // spi19: gpio48..51 func_sel=1 (qup4_se0_l0..l3, verified in pinctrl-art.ko), 6 mA (drv=2), bias-disable
    cfgPin(48, (2u << 6) | (1u << 2) | 0u);
    cfgPin(49, (2u << 6) | (1u << 2) | 0u);
    cfgPin(50, (2u << 6) | (1u << 2) | 0u);
    cfgPin(51, (2u << 6) | (1u << 2) | 3u);

    // Touch IRQ gpio158: GPIO input, pull-up (6 mA field unused for input)
    cfgPin(158, 0x00000003u);
    if (outIrqPre) *outIrqPre = tlmm.r32(158ULL * 0x1000ULL + 4ULL) & 1u;

    // Touch RST gpio66: drive high before enabling output (PaganiInput.cpp:279), then pulse low 20ms -> high 220ms
    setOut(66, 1u);
    cfgPin(66, (1u << 9) | (2u << 6) | 0u);
    setOut(66, 0u);
    IOSleep(20);
    if (outIrqMid) *outIrqMid = tlmm.r32(158ULL * 0x1000ULL + 4ULL) & 1u;
    setOut(66, 1u);
    IOSleep(220);
    if (outIrqPost) *outIrqPost = tlmm.r32(158ULL * 0x1000ULL + 4ULL) & 1u;

    char buf[224];
    snprintf(buf, sizeof(buf),
             "[nx-touch] tlmm cfg: g48=%x->%x g51=%x g66=%x->%x(io=%x) g158=%x->%x\n",
             pre48, tlmm.r32(48ULL * 0x1000ULL), tlmm.r32(51ULL * 0x1000ULL),
             pre66, tlmm.r32(66ULL * 0x1000ULL), tlmm.r32(66ULL * 0x1000ULL + 4ULL) & 3u,
             pre158, tlmm.r32(158ULL * 0x1000ULL));
    logBoth(buf);
}

void inputWorker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "nx819j-input");

    IOService *platform = IOService::getPlatform();
    for (unsigned i = 0; !platform && i < 60u; ++i) {
        IOSleep(100);
        platform = IOService::getPlatform();
    }
    if (!platform) {
        logBoth("[nx-hid] IOPlatformExpert unavailable\n");
        thread_terminate(current_thread());
        return;
    }

    // Wait briefly for IOHIDFamily to be live
    IOSleep(1500);

    MmioWin tlmm;
    if (!tlmm.open(0x0f100000ULL, 0x00100000ULL)) {
        logBoth("[nx-hid] TLMM map failed\n");
        thread_terminate(current_thread());
        return;
    }

    // 1. Initialize SPMI v8 PON observer (RedMagic Power/Home + Vol-) & Publish Buttons HID
    SpmiV8Pon spmiPon;
    const bool ponOk = spmiPon.init();

    const Nx819jHidConfig btnCfg = {
        "SPMI",
        "Nubia",
        "NX819J Hardware Buttons",
        0x19d2u,
        0x8191u,
        0x4e580001u,
        0x01u, // Generic Desktop
        0x06u, // Keyboard (with Consumer Control + Telephony Ring Select report 2)
        kButtonsDescriptor,
        (uint32_t)sizeof(kButtonsDescriptor),
        false,
    };
    IOService *btnDev = nx819j_hid_create_device(platform, &btnCfg);
    if (btnDev) {
        char msg[160];
        snprintf(msg, sizeof(msg),
                 "[nx-hid] buttons active: Power=%s Vol-=pon(%d) Vol+=TLMM101\n",
                 ponOk ? "SPMI-PON(bit7)" : "OFF", ponOk ? 1 : 0);
        logBoth(msg);
    } else {
        logBoth("[nx-hid] buttons HID creation FAILED\n");
    }

    // 2. Bring up Synaptics TCM SPI19 (match PaganiInput.cpp order: SPI/DMA -> loopback check -> RPMh power -> TLMM+reset -> TCM)
    MmioWin qupWrap, spiSe;
    SpiCtx spiCtx = {};
    struct s3910 ts = {};
    IOService *touchDev = nullptr;
    bool touchOnline = false;

    if (enableSpi19Clocks() &&
        qupWrap.open(0x01ac0000ULL, 0x1000ULL) &&
        spiSe.open(0x01a80000ULL, 0x4000ULL)) {
        if (loadGeniSpiFirmware(qupWrap, spiSe)) {
            spiCtx.wrap = &qupWrap;
            spiCtx.se = &spiSe;
            spiCtx.dmaMd = nullptr;
            memset(&spiCtx.spi, 0, sizeof(spiCtx.spi));
            spiCtx.spi.se = {&spiSe, geniSeRd, geniSeWr, geniDelayUs};
            spiCtx.spi.wrapper = {&qupWrap, geniSeRd, geniSeWr, geniDelayUs};
            spiCtx.spi.poll_only = 1;
            spiCtx.spi.allow_fifo_disabled = 1;
            spiCtx.spi.poll_limit = 200000u;

            // Read SE info first: SM8975 spi19 has ifdis=1 (FIFO_IF_DISABLE=1) so switch to SE DMA before geni_spi_init!
            int rinfo = geni_spi_read_info(&spiCtx.spi);
            bool dmaOk = false;
            if (rinfo == 0 && spiCtx.spi.info.fifo_disabled) {
                dmaOk = setupTouchDma(&spiCtx);
            }

            int irc = geni_spi_init(&spiCtx.spi);
            int src = (irc == 0) ? geni_spi_setup(&spiCtx.spi, 0u, 0u) : irc;
            int crc = (src == 0) ? geni_spi_set_clock(&spiCtx.spi, 1000000u, 19200000u, 0u) : src;

            // 1ms internal SE_SPI_LOOPBACK self-test: separates SE-DMA/SMMU engine health from external pins/chip
            int lbRc = -1;
            uint8_t lbRx[4] = {};
            uint32_t lbTxIn = 0, lbRxIn = 0;
            if (crc == 0) {
                const uint8_t lbTx[4] = {0xa5u, 0x5au, 0x12u, 0x34u};
                (void)geni_spi_setup(&spiCtx.spi, GENI_SPI_LOOP, 0u);
                lbRc = geni_spi_transfer(&spiCtx.spi, lbTx, lbRx, sizeof(lbTx), 0);
                lbTxIn = spiCtx.spi.last_tx_in;
                lbRxIn = spiCtx.spi.last_rx_in;
                (void)geni_spi_setup(&spiCtx.spi, 0u, 0u);
            }

            // Enable L4B_E0 (1.8V) & L14B_E0 (3.2V) via RPMh, then configure TLMM (with BIT12 EGPIO_ENABLE=1) & pulse reset
            (void)enableTouchPowerRails();
            uint32_t irqPre = 0, irqMid = 0, irqPost = 0;
            configureTouchPinsAndReset(tlmm, &irqPre, &irqMid, &irqPost);

            char buf[256];
            snprintf(buf, sizeof(buf),
                     "[nx-touch] geni_spi: init=%d clk=%d dma=%d lb(%d)=%02x%02x%02x%02x(ti=%u,ri=%u) fw=%08x ifdis=%x irq158=%u/%u/%u\n",
                     irc, crc, dmaOk ? 1 : 0, lbRc, lbRx[0], lbRx[1], lbRx[2], lbRx[3],
                     lbTxIn, lbRxIn, spiCtx.spi.info.fw_revision, spiCtx.spi.info.if_disable,
                     irqPre, irqMid, irqPost);
            logBoth(buf);

            if (crc == 0) {
                memset(&ts, 0, sizeof(ts));
                ts.bus.context = &spiCtx;
                ts.bus.read = s3910SpiRead;
                ts.bus.write = s3910SpiWrite;
                ts.bus.sleep_ms = s3910SleepMs;

                int trc = -1;
                for (unsigned attempt = 0; attempt < 3u; ++attempt) {
                    trc = s3910_start(&ts);
                    if (trc == 0) break;
                    IOSleep(100);
                }
                if (trc == 0) {
                    (void)geni_spi_set_clock(&spiCtx.spi, 9600000u, 19200000u, 0u); // div=2 exact 9.6 MHz SPI19
                    snprintf(buf, sizeof(buf),
                             "[nx-touch] Synaptics TCM ONLINE! ver=%u mode=%u max=%ux%u cfg=%u\n",
                             ts.version, ts.mode, ts.max_x, ts.max_y, ts.config_size);
                    logBoth(buf);

                    const Nx819jHidConfig touchCfg = {
                        "SPI",
                        "Synaptics",
                        "NX819J Touch Screen",
                        0x06cbu,
                        0x8192u,
                        0x4e580002u,
                        0x0du, // Digitizer
                        0x04u, // Touch Screen
                        kTouchDescriptor,
                        (uint32_t)sizeof(kTouchDescriptor),
                        true,
                    };
                    touchDev = nx819j_hid_create_device(platform, &touchCfg);
                    touchOnline = (touchDev != nullptr);
                } else {
                    uint8_t raw[16] = {};
                    uint8_t ff[16];
                    memset(ff, 0xff, sizeof(ff));
                    int prc = geni_spi_transfer(&spiCtx.spi, ff, raw, sizeof(raw), 0);
                    snprintf(buf, sizeof(buf),
                             "[nx-touch] s3910_start FAIL rc=%d stage=%s detail=%08x raw(%d,ti=%u,ri=%u)=%02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x\n",
                             trc, ts.stage ? ts.stage : "none", ts.detail, prc,
                             spiCtx.spi.last_tx_in, spiCtx.spi.last_rx_in,
                             raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7],
                             raw[8], raw[9], raw[10], raw[11]);
                    logBoth(buf);
                }
            }
        } else {
            logBoth("[nx-touch] spi19 FW load did not activate SPI protocol\n");
        }
    } else {
        logBoth("[nx-touch] spi19 clocks/MMIO init failed\n");
    }

    // 3. Dedicated high-rate touch thread (never stalled by SPMI PON button reads; fresh IOBuffer per report;
    //    zero-coalescing clock_delay_until while active for crisp 240-333Hz sampling & smooth fling inertia).
    struct TouchThreadCtx {
        MmioWin *tlmm;
        struct s3910 *ts;
        IOService *touchDev;
    };
    static TouchThreadCtx gTouchCtx = {};
    if (touchOnline) {
        gTouchCtx = {&tlmm, &ts, touchDev};
        thread_t tth = nullptr;
        auto touchLoop = [](void *arg, wait_result_t) {
            thread_set_thread_name(current_thread(), "nx819j-touch");
            uint32_t rb = 0;
            uint64_t rt = 0;
            const IOReturn irc = armcpu_spi_attach(kNxTouchIrq, false, touchIrq, nullptr, &rb, &rt);
            const bool touchIrqOn = (irc == kIOReturnSuccess);
            if (touchIrqOn) (void)armcpu_spi_mask(kNxTouchIrq, false);
            char ibuf[128];
            snprintf(ibuf, sizeof(ibuf), "[nx-touch] espi920 attach rc=%x rb=%u\n", (unsigned)irc, rb);
            logBoth(ibuf);
            uint32_t seenKick = __atomic_load_n(&gTouchKick, __ATOMIC_ACQUIRE);
            auto *ctx = static_cast<TouchThreadCtx *>(arg);
            struct s3910_frame prevFrame = {};
            uint32_t touchReports = 0;
            uint32_t touchErrors = 0;
            bool fingersDown = false;
            bool touchBound = false;
            for (;;) {
                if (!touchBound) {
                    touchBound = nx819j_hid_bind_event_driver(ctx->touchDev, true);
                }
                const bool irqLow = ((ctx->tlmm->r32(158ULL * 0x1000ULL + 4ULL) & 1u) == 0u);
                const uint32_t kick = __atomic_load_n(&gTouchKick, __ATOMIC_ACQUIRE);
                if (irqLow || kick != seenKick) {
                    seenKick = kick;
                    struct s3910_frame cur = {};
                    const uint64_t tp0 = nowUs();
                    int prc = s3910_poll(ctx->ts, &cur);
                    const uint32_t pollUs = (uint32_t)(nowUs() - tp0);
                    if (prc == 1) {
                        uint8_t report[62];
                        s3910_hid_report(&cur, &prevFrame, report);
                        if (touchBound && report[61] > 0) {
                            // Fresh immutable descriptor per frame (matches PaganiInput.cpp:315 — never mutate an in-flight buffer!)
                            IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::withBytes(report, sizeof(report), kIODirectionNone);
                            if (md) {
                                (void)nx819j_hid_handle_report(ctx->touchDev, md);
                                md->release();
                            }
                            if (++touchReports <= 16u) {
                                char tmsg[128];
                                snprintf(tmsg, sizeof(tmsg), "[nx-touch] report #%u contacts=%u poll=%uus\n",
                                         touchReports, report[61], pollUs);
                                if (touchReports <= 6u) logBoth(tmsg);
                                else printf("%s", tmsg);
                            }
                        }
                        fingersDown = false;
                        for (unsigned i = 0; i < S3910_CONTACTS; ++i) {
                            if (cur.contact[i].active) { fingersDown = true; break; }
                        }
                        prevFrame = cur;
                        touchErrors = 0;
                    } else if (prc == -104) {
                        if (s3910_start(ctx->ts) == 0) {
                            memset(&prevFrame, 0, sizeof(prevFrame));
                            fingersDown = false;
                        }
                    } else if (prc < 0) {
                        if (++touchErrors <= 5u) {
                            printf("[nx-touch] poll err #%u rc=%d stage=%s detail=%08x\n",
                                   touchErrors, prc, ctx->ts->stage ? ctx->ts->stage : "none", ctx->ts->detail);
                        }
                    }
                }
                const bool irqMore = ((ctx->tlmm->r32(158ULL * 0x1000ULL + 4ULL) & 1u) == 0u);
                const uint32_t kickNow = __atomic_load_n(&gTouchKick, __ATOMIC_ACQUIRE);
                if (irqMore || kickNow != seenKick) {
                    if (irqMore) preciseSleepUs(100ull); // queued frame, but a stuck-low line must not peg the CPU
                    continue;
                }
                if (touchIrqOn) {
                    (void)armcpu_spi_mask(kNxTouchIrq, false);
                    if ((ctx->tlmm->r32(158ULL * 0x1000ULL + 4ULL) & 1u) == 0u ||
                        __atomic_load_n(&gTouchKick, __ATOMIC_ACQUIRE) != seenKick) {
                        continue;
                    }
                }
                if (fingersDown) {
                    preciseSleepUs(400ull);
                } else if (!touchIrqOn) {
                    preciseSleepUs(1000ull);
                } else {
                    uint64_t delta = 0;
                    nanoseconds_to_absolutetime(4000000ull, &delta);
                    assert_wait_deadline((event_t)&gTouchKick, THREAD_UNINT, mach_absolute_time() + delta);
                    if (__atomic_load_n(&gTouchKick, __ATOMIC_ACQUIRE) != seenKick) {
                        clear_wait(current_thread(), THREAD_AWAKENED);
                    } else {
                        (void)thread_block(THREAD_CONTINUE_NULL);
                    }
                }
            }
        };
        if (kernel_thread_start(touchLoop, &gTouchCtx, &tth) == KERN_SUCCESS) {
            thread_deallocate(tth);
        }
    }

    // 4. Dedicated low-overhead button polling loop (SPMI v8 PON Power + Vol-, TLMM 101 Vol+)
    bool lastPwr = false, lastVolUp = false, lastVolDn = false;
    uint64_t pwrChgMs = 0, volUpChgMs = 0, volDnChgMs = 0;
    uint8_t lastBtnBits = 0xffu; // force initial {0x02, 0x10} (ring=1, no keys) once IOHIDEventDriver binds
    uint32_t btnEvents = 0;
    bool btnBound = false;

    for (;;) {
        const uint64_t now = nowMs();
        if (btnDev) {
            if (!btnBound) {
                btnBound = nx819j_hid_bind_event_driver(btnDev, false);
            }
            const bool volUpRaw = ((tlmm.r32(101ULL * 0x1000ULL + 4ULL) & 1u) == 0u);
            if (volUpRaw != lastVolUp && (now - volUpChgMs) >= 4ull) {
                lastVolUp = volUpRaw;
                volUpChgMs = now;
            }
            if (ponOk) {
                bool pwrRaw = false, volDnRaw = false;
                if (spmiPon.pollKeys(&pwrRaw, &volDnRaw)) {
                    if (pwrRaw != lastPwr && (now - pwrChgMs) >= 4ull) {
                        lastPwr = pwrRaw;
                        pwrChgMs = now;
                    }
                    if (volDnRaw != lastVolDn && (now - volDnChgMs) >= 4ull) {
                        lastVolDn = volDnRaw;
                        volDnChgMs = now;
                    }
                }
            }
            uint8_t bits = 0x10u; // bit4 = Telephony Ring Select (1 = ring)
            if (lastPwr) bits |= 0x02u;   // Power (0x30) -> RedMagic Power/Home lock-wake key
            if (lastVolUp) bits |= 0x04u; // Volume Increment (0xe9)
            if (lastVolDn) bits |= 0x08u; // Volume Decrement (0xea)
            if (btnBound && bits != lastBtnBits) {
                uint8_t rep[2] = {0x02u, bits};
                IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::withBytes(rep, sizeof(rep), kIODirectionNone);
                if (md) {
                    if (nx819j_hid_handle_report(btnDev, md) == kIOReturnSuccess) {
                        lastBtnBits = bits;
                        if (++btnEvents <= 32u) {
                            char emsg[128];
                            snprintf(emsg, sizeof(emsg),
                                     "[nx-hid] btn report #%u bits=0x%02x (pwr=%u vol+=%u vol-=%u)\n",
                                     btnEvents, bits, (bits >> 1) & 1u, (bits >> 2) & 1u, (bits >> 3) & 1u);
                            if (btnEvents <= 8u) logBoth(emsg);
                            else printf("%s", emsg);
                        }
                    }
                    md->release();
                }
            }
        }
        preciseSleepUs(2000ull); // 2 ms poll, 4 ms edge gap: press-to-report about 2-6 ms
    }
}

volatile uint32_t gInputLaunched = 0;

}  // namespace

extern "C" void nx819j_input_start(void) {
    uint32_t disable = 0;
    if (PE_parse_boot_argn("nx-no-input", &disable, sizeof(disable)) && disable != 0u) {
        return;
    }
    if (__atomic_exchange_n(&gInputLaunched, 1u, __ATOMIC_ACQ_REL) != 0u) {
        return;
    }
    thread_t th = nullptr;
    if (kernel_thread_start(inputWorker, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
        printf("[nx-hid] input worker thread launched\n");
    }
}
