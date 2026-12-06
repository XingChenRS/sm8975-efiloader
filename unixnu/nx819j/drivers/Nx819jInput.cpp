// SPDX-License-Identifier: BSD-2-Clause-Patent
// NX819J (RedMagic 12, SM8975) Stage-3 Input & Hardware Bring-Up:
//   1. Physical Side Buttons (TLMM gpio101 Vol+, TLMM gpio188 Competitive Key -> Home/Menu pulse)
//      published via runtime-adopted IOHIDDevice (Consumer Control + Keyboard).
//   2. Synaptics TCM SPI19 Touchscreen (spi19@0x01a80000, qupv3_4@0x01ac0000):
//      - Loads SM8975 QUPv3 v5.0 SPI SE microcode from Nx819jQupSpiFw.h if FW_REVISION_RO == 0
//      - Configures TLMM gpio48..51 (func_sel=1), resets gpio66 (20ms low / 220ms high), reads IRQ gpio158
//      - Drives Synaptics TouchComm (TCM v1/v2) via QcomGeniSpi FIFO PIO -> 10-finger IOHIDDevice
//        with Touch Valid (0x47) = 1.
//   3. Fixed cmd-db@0x81c60000 VRM lookup + read-only RSC/SPMI telemetry.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "GeniSpi.h"
#include "Nx819jHidDevice.h"
#include "Nx819jQupSpiFw.h"
#include "Nx819jS3910.h"

extern "C" void nx819j_ramoops_tail_puts(const char *s);

namespace {

// Proven UniXNU/ShengHidInput Report 1 (Boot Keyboard) + Report 2 (Consumer Control:
// bit0=Menu/Home 0x40, bit1=Power 0x30, bit2=Vol+ 0xe9, bit3=Vol- 0xea).
static const uint8_t kButtonsDescriptor[] = {
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x01,
    0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x75, 0x08, 0x95, 0x01, 0x81, 0x03,
    0x19, 0x00, 0x29, 0x65, 0x15, 0x00, 0x25, 0x65,
    0x75, 0x08, 0x95, 0x06, 0x81, 0x00,
    0x85, 0x02, 0x05, 0x0c, 0x09, 0x40, 0x09, 0x30, 0x09, 0xe9, 0x09, 0xea, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x04, 0x81, 0x02,
    0x75, 0x04, 0x95, 0x01, 0x81, 0x03, 0xc0
};

// Proven UniXNU/ShengHidInput Report 3: 10-finger Touch Screen with Touch Valid (0x47) = 1.
#define NX_FINGER_DESC \
    0x09, 0x22, 0xa1, 0x02, 0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02, \
    0x09, 0x47, 0x81, 0x02, 0x75, 0x06, 0x95, 0x01, 0x81, 0x03, \
    0x09, 0x51, 0x75, 0x08, 0x95, 0x01, 0x15, 0x00, 0x26, 0xff, 0x00, 0x81, 0x02, \
    0x05, 0x01, 0x09, 0x30, 0x15, 0x00, 0x26, 0xff, 0x7f, 0x75, 0x10, 0x95, 0x01, 0x81, 0x02, \
    0x09, 0x31, 0x81, 0x02, 0x05, 0x0d, 0xc0,

static const uint8_t kTouchDescriptor[] = {
    0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01, 0x85, 0x03,
    NX_FINGER_DESC NX_FINGER_DESC NX_FINGER_DESC NX_FINGER_DESC NX_FINGER_DESC
    NX_FINGER_DESC NX_FINGER_DESC NX_FINGER_DESC NX_FINGER_DESC NX_FINGER_DESC
    0x09, 0x54, 0x75, 0x08, 0x95, 0x01, 0x15, 0x00, 0x26, 0xff, 0x00, 0x81, 0x02, 0xc0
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

// Fixed Qualcomm cmd-db parser matching Linux drivers/soc/qcom/cmd-db.c:
//   +0x00 version(4), +0x04 magic(4)=0x0c0330db, +0x08 rsc_hdr[8] (16B each),
//   +0x88 checksum(4), +0x8c reserved(4), +0x90 data[].
//   entry_header (24B): +0 id[8], +8 priority[2], +16 addr(4), +20 len(2), +22 offset(2).
uint32_t lookupCmdDbFixed(const MmioWin &cmddb, size_t len, const char *name) {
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

void probeCmdDbAndRsc() {
    char buf[256];
    MmioWin cmddb;
    if (cmddb.open(0x81c60000ULL, 0x20000ULL)) {
        uint32_t ver = cmddb.r32(0);
        uint32_t magic = cmddb.r32(4);
        uint32_t ldob4 = lookupCmdDbFixed(cmddb, 0x20000ULL, "ldob4");
        uint32_t ldob14 = lookupCmdDbFixed(cmddb, 0x20000ULL, "ldob14");
        uint32_t ldo4b = lookupCmdDbFixed(cmddb, 0x20000ULL, "ldo4b");
        uint32_t ldo14b = lookupCmdDbFixed(cmddb, 0x20000ULL, "ldo14b");
        snprintf(buf, sizeof(buf),
                 "[nx-hw] cmddb2: ver=%08x magic=%08x ldob4=%08x ldob14=%08x ldo4b=%08x ldo14b=%08x\n",
                 ver, magic, ldob4, ldob14, ldo4b, ldo14b);
        logBoth(buf);

        // Dump first 12 VRM (slv_id=4) LDO names matching "ldo" so we never guess SM8975 naming.
        if (magic == 0x0c0330dbu) {
            for (unsigned s = 0; s < 8; ++s) {
                size_t hdrOff = 8 + s * 16;
                uint32_t w0 = cmddb.r32(hdrOff + 0);
                uint32_t w1 = cmddb.r32(hdrOff + 4);
                uint16_t slvId = (uint16_t)(w0 & 0xffffu);
                uint16_t entOff = (uint16_t)(w0 >> 16);
                uint16_t cnt = (uint16_t)(w1 >> 16);
                if (slvId != 4 || !cnt) continue;
                size_t base = 0x90 + entOff;
                char list[220];
                size_t pos = (size_t)snprintf(list, sizeof(list), "[nx-hw] vrm(cnt=%u):", cnt);
                unsigned shown = 0;
                for (unsigned i = 0; i < cnt && shown < 10; ++i) {
                    size_t e = base + i * 24;
                    if (e + 24 > 0x20000ULL) break;
                    uint32_t id0 = cmddb.r32(e), id1 = cmddb.r32(e + 4), addr = cmddb.r32(e + 16);
                    char nm[9] = {};
                    memcpy(nm, &id0, 4);
                    memcpy(nm + 4, &id1, 4);
                    if (nm[0] == 'l' && nm[1] == 'd' && (nm[3] == 'b' || nm[4] == 'b' || nm[5] == 'b')) {
                        int n = snprintf(list + pos, sizeof(list) - pos, " %s=%x", nm, addr);
                        if (n > 0 && pos + (size_t)n < sizeof(list) - 2) pos += (size_t)n;
                        ++shown;
                    }
                }
                snprintf(list + pos, sizeof(list) - pos, "\n");
                logBoth(list);
            }
        }
    }

    MmioWin rsc, spmi;
    uint32_t rscId = 0, rscCfg = 0, spmiVer = 0;
    if (rsc.open(0x18920000ULL, 0x1000ULL)) {
        rscId = rsc.r32(0x00);
        rscCfg = rsc.r32(0x04);
    }
    if (spmi.open(0x0c400000ULL, 0x1000ULL)) {
        spmiVer = spmi.r32(0x00);
    }
    snprintf(buf, sizeof(buf), "[nx-hw] rsc_drv2: id=%08x cfg=%08x spmi_core0=%08x\n",
             rscId, rscCfg, spmiVer);
    logBoth(buf);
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
    se.w32(SE_GENI_CGC_CTRL, se.r32(SE_GENI_CGC_CTRL) | (1u << 8) | (1u << 9)); // PROG_RAM_HCLK_OFF | SCLK_OFF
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

    // Write FW revision (proto=1, ver=0x10 -> low byte of fw_version per Linux FW_REV_VERSION_MSK 0xff)
    const uint32_t fwRev = (((uint32_t)kNx819jQupSpiProto & 0xffu) << 8) | (kNx819jQupSpiFwVer & 0xffu);
    se.w32(0x1000, fwRev); // SE_GENI_FW_REVISION
    se.w32(0x1004, fwRev); // SE_GENI_S_FW_REVISION

    // Write 447 microcode instructions into SE_GENI_CFG_RAMN (0x1010)
    for (unsigned i = 0; i < kNx819jQupSpiFwCount; ++i) {
        se.w32(0x1010u + (uint64_t)i * 4u, kNx819jQupSpiFwWords[i]);
    }

    // Force default pads + finalize RAM programming & select serial clock
    se.w32(GENI_FORCE_DEFAULT_REG, 1u);
    se.w32(SE_GENI_CGC_CTRL, se.r32(SE_GENI_CGC_CTRL) | (1u << 8) | (1u << 9));
    se.w32(0x2000, se.r32(0x2000) | 1u); // SER_CLK_SEL
    se.w32(SE_GENI_CGC_CTRL, se.r32(SE_GENI_CGC_CTRL) & ~((1u << 8) | (1u << 9)));

    // Enable DMA IF + clear FIFO_IF_DISABLE so FIFO PIO works!
    se.w32(0x2004, se.r32(0x2004) | 1u); // SE_DMA_IF_EN
    se.w32(0x2008, se.r32(0x2008) & ~1u); // SE_FIFO_IF_DISABLE = 0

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
    struct geni_spi spi;
};

uint32_t geniSeRd(void *ctx, uint32_t reg) { return static_cast<MmioWin *>(ctx)->r32(reg); }
void geniSeWr(void *ctx, uint32_t reg, uint32_t val) { static_cast<MmioWin *>(ctx)->w32(reg, val); }
void geniDelayUs(void *, unsigned us) { IODelay(us); }

int s3910SpiRead(void *ctx, uint8_t *buf, size_t len) {
    auto *sc = static_cast<SpiCtx *>(ctx);
    return geni_spi_transfer(&sc->spi, nullptr, buf, len, 0);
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

void configureTouchPinsAndReset(const MmioWin &tlmm) {
    auto cfgPin = [&](unsigned g, uint32_t cfg) {
        tlmm.w32((uint64_t)g * 0x1000ULL + 0x00ULL, cfg);
    };
    auto setOut = [&](unsigned g, uint32_t hi) {
        tlmm.w32((uint64_t)g * 0x1000ULL + 0x04ULL, hi ? 2u : 0u);
    };

    // spi19: gpio48..51 func_sel=1 (qup4_se0), 6 mA (drv=2 -> bits[8:6]=2<<6=0x80), no-pull / CS pull-up
    cfgPin(48, (2u << 6) | (1u << 2) | 0u); // MISO
    cfgPin(49, (2u << 6) | (1u << 2) | 0u); // MOSI
    cfgPin(50, (2u << 6) | (1u << 2) | 0u); // SCLK
    cfgPin(51, (2u << 6) | (1u << 2) | 3u); // CS0 pull-up

    // Touch IRQ gpio158: GPIO input, pull-up
    cfgPin(158, 0x00000003u);

    // Touch RST gpio66: GPIO output, active-low 20ms -> high -> wait 220ms
    cfgPin(66, (1u << 9) | (0u << 6)); // OE=1, 2mA, no-pull
    setOut(66, 0u);
    IOSleep(20);
    setOut(66, 1u);
    IOSleep(220);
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
    probeCmdDbAndRsc();

    MmioWin tlmm;
    if (!tlmm.open(0x0f100000ULL, 0x00100000ULL)) {
        logBoth("[nx-hid] TLMM map failed\n");
        thread_terminate(current_thread());
        return;
    }

    // 1. Publish Physical Side Buttons IOHIDDevice (works immediately via TLMM 101 & 188!)
    const Nx819jHidConfig btnCfg = {
        "GPIO",
        "Nubia",
        "NX819J Hardware Buttons",
        0x19d2u,
        0x8191u,
        0x4e580001u,
        0x01u, // Generic Desktop
        0x06u, // Keyboard (with Consumer Control report 2)
        kButtonsDescriptor,
        (uint32_t)sizeof(kButtonsDescriptor),
        false,
    };
    IOService *btnDev = nx819j_hid_create_device(platform, &btnCfg);
    if (btnDev) {
        logBoth("[nx-hid] buttons active: TLMM101=Vol+, TLMM188(switch)=Home/Menu\n");
    } else {
        logBoth("[nx-hid] buttons HID creation FAILED\n");
    }

    // 2. Bring up Synaptics TCM SPI19 Touchscreen
    MmioWin qupWrap, spiSe;
    SpiCtx spiCtx = {};
    struct s3910 ts = {};
    IOService *touchDev = nullptr;
    bool touchOnline = false;

    if (enableSpi19Clocks() &&
        qupWrap.open(0x01ac0000ULL, 0x1000ULL) &&
        spiSe.open(0x01a80000ULL, 0x4000ULL)) {
        if (loadGeniSpiFirmware(qupWrap, spiSe)) {
            configureTouchPinsAndReset(tlmm);

            spiCtx.wrap = &qupWrap;
            spiCtx.se = &spiSe;
            memset(&spiCtx.spi, 0, sizeof(spiCtx.spi));
            spiCtx.spi.se = {&spiSe, geniSeRd, geniSeWr, geniDelayUs};
            spiCtx.spi.wrapper = {&qupWrap, geniSeRd, geniSeWr, geniDelayUs};
            spiCtx.spi.poll_only = 1;
            spiCtx.spi.allow_fifo_disabled = 1;
            spiCtx.spi.poll_limit = 200000u;

            int irc = geni_spi_init(&spiCtx.spi);
            int src = (irc == 0) ? geni_spi_setup(&spiCtx.spi, 0u, 0u) : irc;
            int crc = (src == 0) ? geni_spi_set_clock(&spiCtx.spi, 1000000u, 19200000u, 0u) : src;

            char buf[256];
            uint32_t irqLvl = tlmm.r32(158ULL * 0x1000ULL + 4ULL) & 1u;
            snprintf(buf, sizeof(buf),
                     "[nx-touch] geni_spi: init=%d setup=%d clk=%d fifo=%u/%ub irq158=%u\n",
                     irc, src, crc, spiCtx.spi.info.tx_fifo_depth, spiCtx.spi.info.fifo_width_bits, irqLvl);
            logBoth(buf);

            if (crc == 0) {
                memset(&ts, 0, sizeof(ts));
                ts.bus.context = &spiCtx;
                ts.bus.read = s3910SpiRead;
                ts.bus.write = s3910SpiWrite;
                ts.bus.sleep_ms = s3910SleepMs;

                int trc = s3910_start(&ts);
                if (trc != 0) {
                    // One retry after brief delay in case controller was still booting post-reset
                    IOSleep(100);
                    trc = s3910_start(&ts);
                }
                if (trc == 0) {
                    (void)geni_spi_set_clock(&spiCtx.spi, 4800000u, 19200000u, 0u);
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
                    int prc = geni_spi_transfer(&spiCtx.spi, nullptr, raw, sizeof(raw), 0);
                    snprintf(buf, sizeof(buf),
                             "[nx-touch] s3910_start FAIL rc=%d stage=%s detail=%08x raw(%d)=%02x%02x%02x%02x %02x%02x%02x%02x\n",
                             trc, ts.stage ? ts.stage : "none", ts.detail, prc,
                             raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7]);
                    logBoth(buf);
                }
            }
        } else {
            logBoth("[nx-touch] spi19 FW load did not activate SPI protocol\n");
        }
    } else {
        logBoth("[nx-touch] spi19 clocks/MMIO init failed\n");
    }

    // 3. Unified low-overhead polling loop (Buttons + Touch)
    uint32_t lastSwitch = tlmm.r32(188ULL * 0x1000ULL + 4ULL) & 1u;
    uint64_t switchChangeMs = 0;
    uint64_t homePulseUntilMs = 0;
    bool lastVolUp = false;
    uint64_t volChangeMs = 0;
    uint8_t lastBtnBits = 0;
    uint32_t btnEvents = 0;

    struct s3910_frame prevFrame = {};
    uint32_t touchReports = 0;
    uint32_t touchErrors = 0;
    bool fingersDown = false;

    for (;;) {
        const uint64_t now = nowMs();

        // --- Buttons poll (TLMM 101 Vol+ active-low, TLMM 188 Competitive Key toggle -> 120ms Home pulse) ---
        if (btnDev) {
            const bool volRaw = ((tlmm.r32(101ULL * 0x1000ULL + 4ULL) & 1u) == 0u);
            if (volRaw != lastVolUp && (now - volChangeMs) >= 30ull) {
                lastVolUp = volRaw;
                volChangeMs = now;
            }
            const uint32_t swRaw = tlmm.r32(188ULL * 0x1000ULL + 4ULL) & 1u;
            if (swRaw != lastSwitch && (now - switchChangeMs) >= 60ull) {
                lastSwitch = swRaw;
                switchChangeMs = now;
                homePulseUntilMs = now + 120ull;
            }
            uint8_t bits = 0;
            if (now < homePulseUntilMs) bits |= 0x01u; // Menu / Home
            if (lastVolUp) bits |= 0x04u;              // Volume Increment
            if (bits != lastBtnBits) {
                uint8_t rep[2] = {0x02u, bits};
                IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::withBytes(rep, sizeof(rep), kIODirectionNone);
                if (md) {
                    if (nx819j_hid_handle_report(btnDev, md) == kIOReturnSuccess) {
                        lastBtnBits = bits;
                        if (++btnEvents <= 16u) {
                            printf("[nx-hid] btn report #%u bits=0x%02x (home=%u vol+=%u)\n",
                                   btnEvents, bits, bits & 1u, (bits >> 2) & 1u);
                        }
                    }
                    md->release();
                }
            }
        }

        // --- Synaptics Touch poll ---
        if (touchOnline) {
            const bool irqLow = ((tlmm.r32(158ULL * 0x1000ULL + 4ULL) & 1u) == 0u);
            if (irqLow || fingersDown) {
                struct s3910_frame cur = {};
                int prc = s3910_poll(&ts, &cur);
                if (prc == 1) {
                    uint8_t report[62];
                    s3910_hid_report(&cur, &prevFrame, report);
                    if (report[61] > 0) {
                        IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::withBytes(report, sizeof(report), kIODirectionNone);
                        if (md) {
                            (void)nx819j_hid_handle_report(touchDev, md);
                            md->release();
                        }
                        if (++touchReports <= 8u) {
                            printf("[nx-touch] report #%u contacts=%u\n", touchReports, report[61]);
                        }
                    }
                    fingersDown = false;
                    for (unsigned i = 0; i < S3910_CONTACTS; ++i) {
                        if (cur.contact[i].active) { fingersDown = true; break; }
                    }
                    prevFrame = cur;
                    touchErrors = 0;
                } else if (prc < 0 && ++touchErrors <= 5u) {
                    printf("[nx-touch] poll err #%u rc=%d stage=%s detail=%08x\n",
                           touchErrors, prc, ts.stage ? ts.stage : "none", ts.detail);
                }
            }
        }

        IOSleep((touchOnline && (fingersDown || ((tlmm.r32(158ULL * 0x1000ULL + 4ULL) & 1u) == 0u))) ? 8u : 25u);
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
