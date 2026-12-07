// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 XingChenRS <https://github.com/XingChenRS>
// Shared SM8975 (Hawi) RPMh CMD-DB + apps_rsc DRV-2 (0x18920000, RSC v4.5) active AMC client.
// Register layout verified against Linux drivers/soc/qcom/rpmh-rsc.c (rpmh_rsc_reg_offset_ver_3_0,
// used for all RSC major >= 3) and SM8975 vendor_boot_a.img DTB[0]:
//   apps_rsc@18920000: drv-id=2, tcs-offset=0xd00, tcs-distance=0x2a0, ACTIVE_TCS=3 (slots 0..2).
#include "Nx819jRpmh.h"

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <libkern/libkern.h>
#include <string.h>

namespace {

struct RpmhWin {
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
    ~RpmhWin() { close(); }
};

bool wrChecked(const RpmhWin &w, uint32_t off, uint32_t val) {
    w.w32(off, val);
    for (unsigned i = 0; i < 100u; ++i) {
        if (w.r32(off) == val) return true;
        IODelay(1);
    }
    return false;
}

volatile uint32_t gDrv2Lock = 0;

bool acquireDrv2Lock() {
    for (unsigned i = 0; i < 200000u; ++i) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&gDrv2Lock, &expected, 1u, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            return true;
        }
        IODelay(10);
    }
    return false;
}

void releaseDrv2Lock() {
    __atomic_store_n(&gDrv2Lock, 0u, __ATOMIC_RELEASE);
}

enum : uint32_t {
    kRscId            = 0x00u,
    kRscPrntChldCfg   = 0x0cu,
    kRscTcsBase       = 0xd00u,
    kRscTcsStride     = 0x2a0u,
    kRscActiveTcsCnt  = 3u,
    kRscIrqEnable     = kRscTcsBase + 0x0u,
    kRscIrqStatus     = kRscTcsBase + 0x4u,
    kRscIrqClear      = kRscTcsBase + 0x8u,

    kMsgIdWriteResp   = 0x00010108u, // WRITE | RESP_REQ | LEN=8
    kCmdCompleteMask  = 0x00010100u, // ISSUED | COMPL
    kAmcEnable        = 0x00010000u,
    kAmcTrigger       = 0x01000000u,
};

struct RscLayout {
    uint32_t wait;
    uint32_t control;
    uint32_t status;
    uint32_t enable;
    uint32_t msgid;
    uint32_t stride;
};

} // namespace

extern "C" int nx819j_cmddb_find(const char *name, uint32_t *outAddr, uint16_t *outSlv,
                                 uint8_t *auxBuf, uint32_t auxCap, uint32_t *outAuxLen) {
    if (!name || !name[0]) return -22;
    RpmhWin db;
    if (!db.open(NX819J_CMD_DB_PA, NX819J_CMD_DB_SZ)) return -5;
    if (db.r32(4u) != 0x0c0330dbu) return -19;

    uint32_t want0 = 0, want1 = 0;
    char padded[8] = {};
    for (unsigned k = 0; k < 8u && name[k]; ++k) padded[k] = name[k];
    memcpy(&want0, padded, 4);
    memcpy(&want1, padded + 4, 4);

    for (unsigned s = 0; s < 8u; ++s) {
        const uint32_t hdrOff = 8u + s * 16u;
        const uint32_t w0 = db.r32(hdrOff + 0u);
        const uint32_t w1 = db.r32(hdrOff + 4u);
        const uint16_t slvId = (uint16_t)(w0 & 0xffffu);
        const uint16_t entOff = (uint16_t)(w0 >> 16);
        const uint16_t dataOff = (uint16_t)(w1 & 0xffffu);
        const uint16_t cnt = (uint16_t)(w1 >> 16);
        if (!slvId || !cnt) continue;
        const uint32_t tableBase = 0x90u + entOff;
        const uint32_t dataBase = 0x90u + dataOff;
        for (unsigned i = 0; i < cnt; ++i) {
            const uint32_t e = tableBase + i * 24u;
            if (e + 24u > NX819J_CMD_DB_SZ) break;
            if (db.r32(e) == want0 && db.r32(e + 4u) == want1) {
                const uint32_t addr = db.r32(e + 16u);
                const uint32_t lenOff = db.r32(e + 20u);
                const uint16_t auxLen = (uint16_t)(lenOff & 0xffffu);
                const uint16_t auxRel = (uint16_t)(lenOff >> 16);
                if (outAddr) *outAddr = addr;
                if (outSlv) *outSlv = slvId;
                if (outAuxLen) *outAuxLen = auxLen;
                if (auxBuf && auxCap && auxLen) {
                    const uint32_t copyLen = auxLen < auxCap ? auxLen : auxCap;
                    const uint32_t src = dataBase + auxRel;
                    if (src + copyLen <= NX819J_CMD_DB_SZ) {
                        for (uint32_t b = 0; b < copyLen; ++b) {
                            const uint32_t w = db.r32((src + b) & ~3u);
                            auxBuf[b] = (uint8_t)((w >> (((src + b) & 3u) * 8u)) & 0xffu);
                        }
                    }
                }
                return 0;
            }
        }
    }
    return -19;
}

extern "C" int nx819j_rpmh_send_active(const Nx819jRpmhCmd *cmds, unsigned count,
                                       uint32_t waitMask, Nx819jRpmhResult *out) {
    Nx819jRpmhResult res = {};
    res.tcs = 0xffffffffu;
    if (!cmds || !count || count > 16u || !waitMask || (waitMask & ~((1u << count) - 1u))) {
        if (out) *out = res;
        return -22;
    }

    res.step = 1u;
    if (!acquireDrv2Lock()) {
        if (out) *out = res;
        return -16;
    }

    int rc = 0;
    RpmhWin rsc;
    if (!rsc.open(NX819J_RSC_DRV2_PA, NX819J_RSC_DRV2_SZ)) {
        rc = -5;
        goto done;
    }

    res.step = 2u;
    res.rsc_id = rsc.r32(kRscId);
    res.rsc_cfg = rsc.r32(kRscPrntChldCfg);
    {
        const uint32_t major = (res.rsc_id >> 16) & 0xffu;
        if (major < 2u || major > 8u) {
            rc = -95;
            goto done;
        }
        const RscLayout l = (major == 2u)
            ? RscLayout{0x10u, 0x14u, 0x18u, 0x1cu, 0x30u, 20u}
            : RscLayout{0x20u, 0x24u, 0x28u, 0x2cu, 0x34u, 24u};

        res.step = 3u;
        uint32_t slot = kRscActiveTcsCnt;
        for (uint32_t s = 0; s < kRscActiveTcsCnt; ++s) {
            const uint32_t b = kRscTcsBase + s * kRscTcsStride;
            const uint32_t ctrl = rsc.r32(b + l.control);
            const uint32_t en = rsc.r32(b + l.enable);
            const uint32_t wt = rsc.r32(b + l.wait);
            const uint32_t st = rsc.r32(b + l.status);
            const uint32_t is = rsc.r32(kRscIrqStatus);
            if (ctrl == 0u && en == 0u && wt == 0u && st == 1u && (is & (1u << s)) == 0u) {
                slot = s;
                break;
            }
        }
        if (slot == kRscActiveTcsCnt) {
            rc = -16;
            goto done;
        }
        res.tcs = slot;
        const uint32_t base = kRscTcsBase + slot * kRscTcsStride;
        const uint32_t bit = 1u << slot;
        const uint32_t allMask = (1u << count) - 1u;

        res.step = 4u;
        const uint32_t savedIrq = rsc.r32(kRscIrqEnable);
        if (!wrChecked(rsc, kRscIrqEnable, savedIrq & ~bit)) {
            rc = -5;
            goto done;
        }

        res.step = 5u;
        bool progOk = true;
        for (unsigned i = 0; progOk && i < count; ++i) {
            const uint32_t at = base + l.msgid + i * l.stride;
            progOk = wrChecked(rsc, at + 0u, kMsgIdWriteResp) &&
                     wrChecked(rsc, at + 4u, cmds[i].addr) &&
                     wrChecked(rsc, at + 8u, cmds[i].data);
        }
        if (progOk) {
            progOk = wrChecked(rsc, base + l.wait, waitMask) &&
                     wrChecked(rsc, base + l.enable, allMask) &&
                     wrChecked(rsc, base + l.control, kAmcEnable);
        }
        if (!progOk) {
            rc = -5;
        } else {
            res.step = 6u;
            rsc.w32(base + l.control, kAmcEnable | kAmcTrigger);
            res.step = 7u;
            rc = -110;
            for (uint32_t p = 0; p < 500u; ++p) {
                IODelay(1000);
                res.polls = p + 1u;
                res.status = rsc.r32(base + l.status);
                bool doneAll = (res.status == 1u);
                for (unsigned i = 0; i < count; ++i) {
                    const uint32_t cs = rsc.r32(base + l.msgid + 12u + i * l.stride);
                    if (i < 4u) res.cmd_sts[i] = cs;
                    if (cs == 0xffffffffu || (cs & kCmdCompleteMask) != kCmdCompleteMask) {
                        doneAll = false;
                    }
                }
                if (doneAll) {
                    rc = 0;
                    break;
                }
            }
            if (rc != 0) {
                // Keep triggered TCS quarantined if timed out (never reuse an in-flight TCS).
                goto done;
            }
        }

        // Return completed (or untriggered) TCS cleanly to idle pool.
        res.step = 8u;
        (void)wrChecked(rsc, base + l.control, kAmcEnable);
        (void)wrChecked(rsc, base + l.control, 0u);
        (void)wrChecked(rsc, base + l.enable, 0u);
        (void)wrChecked(rsc, base + l.wait, 0u);
        rsc.w32(kRscIrqClear, bit);
        const uint32_t curIrq = rsc.r32(kRscIrqEnable);
        (void)wrChecked(rsc, kRscIrqEnable, (curIrq & ~bit) | (savedIrq & bit));
        if (rc == 0) res.step = 9u;
    }

done:
    releaseDrv2Lock();
    if (out) *out = res;
    return rc;
}

extern "C" int nx819j_rpmh_vrm_enable(const char *name, uint32_t mv, uint32_t mode,
                                      uint32_t *outAddr, Nx819jRpmhResult *out) {
    uint32_t addr = 0;
    uint16_t slv = 0;
    int rc = nx819j_cmddb_find(name, &addr, &slv, nullptr, 0, nullptr);
    if (outAddr) *outAddr = addr;
    if (rc != 0) return rc;
    if (slv != NX819J_CMDDB_SLV_VRM || (addr & 0xfu) != 0u) return -71;

    const Nx819jRpmhCmd cmds[3] = {
        {addr + NX819J_VRM_REG_VOLTAGE, mv},
        {addr + NX819J_VRM_REG_MODE, mode},
        {addr + NX819J_VRM_REG_ENABLE, 1u},
    };
    return nx819j_rpmh_send_active(cmds, 3u, 0x7u, out);
}
