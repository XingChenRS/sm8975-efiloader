#!/usr/bin/env python3
"""Stage-2 macOS CI preparation for SM8975 (NX819J) iOS 27 (iPhone17,2 24A446):
  1. Clones ShengUfs & UniXNU-sheng runtime glue and applies SM8975 hardware fixes:
       - apps_smmu @ 0x02e00000 (size 0x100000) instead of SM8550 0x15000000 (0xd0000)
       - gcc-hawi.c UFS clock offsets
       - pure polling mode (masks UFSHCI IRQ on GICv3.1 ESPI 329)
       - LUN0 partition target "ios_userdata" (LBA 44247808..61025023)
  2. Decrypts OS & SystemOS from IPSW, generates/reuses cached RSA-3072 owner key,
     computes VerifiedRoot headers + .vroot SHA-256 block tables.
  3. Builds/reuses cached 42 GiB APFS Data seed (data-skip-setup.dbr, Setup skipped,
     auto-dim disabled), extracts its exact APFS VolumeUUID into XNU_OWNER_DATA_VOLUME_UUID,
     and bundles unchanged Apple IPSW trustcaches (owner-trust.bundle).
"""
from __future__ import annotations

import argparse
import hashlib
import io
import json
import os
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import uuid
from pathlib import Path


def run(cmd: list, **kwargs):
    print("+", " ".join(str(x) for x in cmd), flush=True)
    return subprocess.run([str(x) for x in cmd], check=True, **kwargs)


def patch_sheng_ufs_dir(ufs_dir: Path) -> None:
    if not ufs_dir.is_dir():
        return
    # 1. GccUfs.h: SM8975 (gcc-hawi.c) UFS clock branch offsets
    gcc_h = ufs_dir / "GccUfs.h"
    if gcc_h.is_file():
        txt = gcc_h.read_text()
        repls = [
            ("#define GCC_UFS_PHY_AHB_ENABLE        0x77024", "#define GCC_UFS_PHY_AHB_ENABLE        0x77028"),
            ("#define GCC_UFS_PHY_TX_SYMBOL0_ENABLE 0x77028", "#define GCC_UFS_PHY_TX_SYMBOL0_ENABLE 0x7702c"),
            ("#define GCC_UFS_PHY_RX_SYMBOL0_ENABLE 0x7702c", "#define GCC_UFS_PHY_RX_SYMBOL0_ENABLE 0x77030"),
            ("#define GCC_UFS_PHY_UNIPRO_CORE_ENABLE 0x77068", "#define GCC_UFS_PHY_UNIPRO_CORE_ENABLE 0x7706c"),
            ("#define GCC_UFS_PHY_ICE_CORE_ENABLE   0x77074", "#define GCC_UFS_PHY_ICE_CORE_ENABLE   0x7707c"),
            ("#define GCC_UFS_PHY_PHY_AUX_ENABLE    0x770b0", "#define GCC_UFS_PHY_PHY_AUX_ENABLE    0x770bc"),
            ("#define GCC_UFS_PHY_RX_SYMBOL1_ENABLE 0x770cc", "#define GCC_UFS_PHY_RX_SYMBOL1_ENABLE 0x770d8"),
            ("#define GCC_AGGRE_UFS_PHY_AXI_ENABLE  0x770e4", "#define GCC_AGGRE_UFS_PHY_AXI_ENABLE  0x770f0"),
        ]
        for a, b in repls:
            txt = txt.replace(a, b)
        gcc_h.write_text(txt)

    # 2. SmmuTakeover.h:
    #    (a) SM8975 apps_smmu has 128 global pages + 81 context banks (0xd1000 <= 0x100000)
    #    (b) RedMagic 12 (NX819J) UEFI ALREADY configures a Gunyah-authorized VA64 bypass bank for
    #        UFS SID 0x60: SMR[2]=0x80000060, S2CR[2]=0x00000002 (Bank 2), CBAR[2]=0x0001f030
    #        (S1_TRANS_S2_BYPASS, MEMATTR=0xF, VMID=0x30), CBA2R[2]=1 (VA64), SCTLR[2]=0x0a9f00e0
    #        (M=0, Inner-Shareable). Moving SID 0x60 to Bank 80 (VMID=0x00, SCTLR=0) stalled DMA!
    #        Preserve any existing exact-match VA64 bypass bank completely untouched.
    smmu_h = ufs_dir / "SmmuTakeover.h"
    if smmu_h.is_file():
        stxt = smmu_h.read_text().replace("0xd0000", "0x100000")
        if "bool preserveExisting = false;" not in stxt:
            old_struct = "  bool reuse = false;\n  const char *error = nullptr;"
            new_struct = "  bool reuse = false;\n  bool preserveExisting = false;\n  const char *error = nullptr;"
            if old_struct not in stxt:
                raise RuntimeError(f"Could not patch UfsSmmuPlan struct in {smmu_h}")
            stxt = stxt.replace(old_struct, new_struct, 1)

            old_free = "    if (!(smr & 0x80000000U)) {\n      if (!p.reuse) p.slot = i;\n      continue;\n    }"
            new_free = "    if (!(smr & 0x80000000U)) {\n      if (!p.reuse && !p.preserveExisting) p.slot = i;\n      continue;\n    }"
            if old_free not in stxt:
                raise RuntimeError(f"Could not patch free-slot check in {smmu_h}")
            stxt = stxt.replace(old_free, new_free, 1)

            old_match = """    if (match) {
      ++matches;
      if (matches > 1 || mask || !ourBank) {
        p.slot = i; p.smr = smr; p.s2cr = s2cr;
        p.error = "conflicting UFS stream mapping"; return p;
      }
      p.reuse = true; p.slot = i;
    } else if (ourBank) {"""
            new_match = """    if (match) {
      ++matches;
      if (matches > 1 || mask) {
        p.slot = i; p.smr = smr; p.s2cr = s2cr;
        p.error = "conflicting UFS stream mapping"; return p;
      }
      if (ourBank) {
        p.reuse = true; p.slot = i; p.smr = smr; p.s2cr = s2cr;
      } else if (((s2cr >> 16) & 3U) == 0U) {
        unsigned eb = s2cr & 255U;
        if (eb < banks) {
          uint32_t eCbar = read(0x1000 + 4 * eb);
          uint32_t eCba2r = read(0x1800 + 4 * eb);
          uint32_t eSctlr = read((p.pages + eb) * 4096U);
          if ((((eCbar >> 16) & 3U) == 1U) && ((eCba2r & 1U) == 1U) && ((eSctlr & 1U) == 0U)) {
            p.bank = eb; p.slot = i; p.smr = smr; p.s2cr = s2cr;
            p.reuse = true; p.preserveExisting = true;
            continue;
          }
        }
        p.slot = i; p.smr = smr; p.s2cr = s2cr;
        p.error = "conflicting UFS stream mapping"; return p;
      } else {
        p.slot = i; p.smr = smr; p.s2cr = s2cr;
        p.error = "conflicting UFS stream mapping"; return p;
      }
    } else if (ourBank && !p.preserveExisting) {"""
            if old_match not in stxt:
                raise RuntimeError(f"Could not patch match branch in {smmu_h}")
            stxt = stxt.replace(old_match, new_match, 1)

            old_sctlr = """  uint32_t sctlr = read((p.pages + p.bank) * 4096);
  if ((sctlr & 1) || (p.reuse && (sctlr || read(0x1000 + 4 * p.bank) != 0x10000 ||
                                (read(0x1800 + 4 * p.bank) & ~1U)))) {
    p.error = "reserved context bank not bypass"; return p;
  }"""
            new_sctlr = """  uint32_t sctlr = read((p.pages + p.bank) * 4096);
  if (p.preserveExisting) {
    if (sctlr & 1U) {
      p.error = "existing bypass bank enabled"; return p;
    }
  } else if ((sctlr & 1) || (p.reuse && (sctlr || read(0x1000 + 4 * p.bank) != 0x10000 ||
                                (read(0x1800 + 4 * p.bank) & ~1U)))) {
    p.error = "reserved context bank not bypass"; return p;
  }"""
            if old_sctlr not in stxt:
                raise RuntimeError(f"Could not patch sctlr check in {smmu_h}")
            stxt = stxt.replace(old_sctlr, new_sctlr, 1)

            old_cfg_top = """  if (p.error) return p.error;
  unsigned cb = (p.pages + p.bank) * 4096;"""
            new_cfg_top = """  if (p.error) return p.error;
  unsigned cb = (p.pages + p.bank) * 4096;
  if (p.preserveExisting) {
    if ((read(cb) & 1U) != 0U || (read(0x1800 + 4 * p.bank) & 1U) != 1U)
      return "SMMU preserved bank readback";
    if (read(0x800 + 4 * p.slot) != (0x80000000U | stream) ||
        (((read(0xc00 + 4 * p.slot) >> 16) & 3U) != 0U) ||
        ((read(0xc00 + 4 * p.slot) & 255U) != p.bank))
      return "SMMU preserved stream readback";
    return nullptr;
  }"""
            if old_cfg_top not in stxt:
                raise RuntimeError(f"Could not patch configureUfsSmmu top in {smmu_h}")
            stxt = stxt.replace(old_cfg_top, new_cfg_top, 1)
        smmu_h.write_text(stxt)

    # 3. RootLayout.h & RootQueue.h:
    #    - RootLayout.h: bind strictly to Slot 12 "ios_userdata" (never touch Android "userdata"!)
    #    - RootQueue.h: use yield instead of IODelay(10) in early-boot hostWaitRegister (SM8750/SM8975 Oryon)
    rl_h = ufs_dir / "RootLayout.h"
    if rl_h.is_file():
        rl_h.write_text(
            rl_h.read_text().replace(
                'static const char wanted[] = "userdata";',
                'static const char wanted[] = "ios_userdata";',
            )
        )
    rq_h = ufs_dir / "RootQueue.h"
    if rq_h.is_file():
        rq_txt = rq_h.read_text()
        if '__asm__ volatile ("yield")' not in rq_txt:
            rq_txt = rq_txt.replace('    IODelay (10);', '    __asm__ volatile ("yield");')
            rq_h.write_text(rq_txt)

    # 4. NativeUfs.cpp:
    #    (a) apps_smmu @ 0x02e00000 (size 0x100000) & real SM8975 GICv3.1 ESPI 329 (INTID 4425) interrupt mode!
    #        Also replace IODelay(2) in UfsWaitStep::Pause with a true hardware cntpct_el0 2us spin so
    #        early-boot / non-IRQ fallback NEVER blocks on a coalesced XNU timer (fixes R26d CMD #89152 polls=2 panic!).
    #    (b) SM8975 UFSHCI 5.0 bring-up diagnostics + auto-clear REG_UFS_CONFIG.MCQE + DME_HIBERNATE_EXIT
    nufs_cpp = ufs_dir / "NativeUfs.cpp"
    if nufs_cpp.is_file():
        txt = nufs_cpp.read_text()
        txt = txt.replace("0x15000000ULL", "0x02e00000ULL").replace("0xd0000", "0x100000")
        txt = txt.replace(
            "constexpr uint32_t kUfsIrq = 265 + 32;",
            "constexpr uint32_t kUfsIrq = 4096 + 329; /* SM8975 GICv3.1 ESPI 329 (INTID 4425) */",
        )
        # Remove legacy pure-polling stub if present from cached tree
        txt = txt.replace(
            "static void hostEnableInterrupt (void)\n{\n  /* SM8975 uses GICv3.1 ESPI 329; keep UFSHCI in pure polling mode! */\n  return;",
            "static void hostEnableInterrupt (void)\n{",
        )
        # Never block on a coalesced XNU timer inside UfsWaitStep::Pause (fixes polls=2 false timeout panic!)
        old_pause = "  if (step == UfsWaitStep::Pause) {\n    IODelay (2);"
        new_pause = (
            "  if (step == UfsWaitStep::Pause) {\n"
            "    uint64_t t0 = 0, t1 = 0; __asm__ volatile (\"mrs %0, cntpct_el0\" : \"=r\" (t0));\n"
            "    do { __asm__ volatile (\"yield\\n\\tmrs %0, cntpct_el0\" : \"=r\" (t1)); } while ((t1 - t0) < 38ULL);"
        )
        if old_pause in txt:
            txt = txt.replace(old_pause, new_pause, 1)
        if "nx819jUfsLogPreTakeover" not in txt:
            helper_anchor = "static bool hostBringUp (const char **why)\n{"
            helper_code = """extern "C" void nx819j_ramoops_puts (const char *s) __attribute__((weak_import));
static void nx819jUfsLog (const char *s)
{
  if (&nx819j_ramoops_puts != nullptr) nx819j_ramoops_puts (s);
}
static uint32_t nx819jUicCmd (uintptr_t hc, uint32_t cmd, uint32_t arg1, uint32_t *outArg2, uint32_t *outArg3, uint32_t *outIs)
{
  uint64_t dl = 0;
  clock_interval_to_deadline (100, kMillisecondScale, &dl);
  while (!(read32 (hc, 0x30) & 0x8U)) {
    if (mach_absolute_time () >= dl) return 0xffffffffU;
    __asm__ volatile ("yield");
  }
  const uint32_t clr = (cmd == 0x18U) ? 0x420U : 0x400U; /* UCCS | UHXS (bit 5 = 0x20) for DME_HIBERNATE_EXIT (0x18) */
  write32 (hc, 0x20, clr);
  __asm__ volatile ("dsb sy" ::: "memory");
  write32 (hc, 0x94, arg1);
  write32 (hc, 0x98, 0);
  write32 (hc, 0x9c, 0);
  write32 (hc, 0x90, cmd);
  __asm__ volatile ("dsb sy" ::: "memory");
  uint32_t isv = 0;
  clock_interval_to_deadline (200, kMillisecondScale, &dl);
  for (;;) {
    isv = read32 (hc, 0x20);
    if (isv & 0x400U) break;
    if (mach_absolute_time () >= dl) break;
    __asm__ volatile ("yield");
  }
  uint32_t a2 = read32 (hc, 0x98);
  if ((isv & 0x400U) && !(a2 & 0xffU) && cmd == 0x18U && !(isv & (kUfsFatalStatus | 4U))) {
    clock_interval_to_deadline (500, kMillisecondScale, &dl);
    for (;;) {
      isv = read32 (hc, 0x20);
      if (isv & 0x20U) break;
      if (mach_absolute_time () >= dl) break;
      __asm__ volatile ("yield");
    }
  }
  uint32_t a3 = read32 (hc, 0x9c);
  if (outArg2) *outArg2 = a2;
  if (outArg3) *outArg3 = a3;
  if (outIs) *outIs = isv;
  write32 (hc, 0x20, isv & clr);
  return (isv & 0x400U) ? (a2 & 0xffU) : 0xfffffffeU;
}
static void nx819jSyncUfsSmmu (uintptr_t smmu)
{
  if (!smmu) return;
  /* Qualcomm trapped MMIO requires non-WZR value (QCOM_DUMMY_VAL = 0xffffffff). */
  write32 (smmu, 0x68, 0xffffffffU); /* TLBIALLNSNH */
  __asm__ volatile ("dsb sy" ::: "memory");
  write32 (smmu, 0x70, 0xffffffffU); /* sTLBGSYNC */
  __asm__ volatile ("dsb sy" ::: "memory");
  uint64_t dl = 0;
  clock_interval_to_deadline (100, kMillisecondScale, &dl);
  while (read32 (smmu, 0x74) & 1U) {
    if (mach_absolute_time () >= dl) break;
    __asm__ volatile ("yield");
  }
}
static uint64_t gNx819jFwUtrl = 0;
static void nx819jUfsLogPreTakeover (uintptr_t hc)
{
  char buf[256];
  uint32_t utrlLo = read32 (hc, 0x50), utrlHi = read32 (hc, 0x54);
  gNx819jFwUtrl = (uint64_t (utrlHi) << 32) | utrlLo;
  snprintf (buf, sizeof (buf),
    "[nx-ufs] pre: cap=%08x ver=%08x hcs=%08x hce=%08x is=%08x ie=%08x rsr=%08x db=%08x cnr=%08x\\n",
    read32 (hc, 0x00), read32 (hc, 0x08), read32 (hc, 0x30), read32 (hc, 0x34),
    read32 (hc, 0x20), read32 (hc, 0x24), read32 (hc, 0x60), read32 (hc, 0x58), read32 (hc, 0x64));
  nx819jUfsLog (buf);
  snprintf (buf, sizeof (buf),
    "[nx-ufs] pre2: cfg300=%08x hwver=%08x cfg1=%08x cfg2=%08x cfg3=%08x utrl=%08x_%08x\\n",
    read32 (hc, 0x300), read32 (hc, 0xe4), read32 (hc, 0xdc), read32 (hc, 0xe0), read32 (hc, 0xe8),
    utrlHi, utrlLo);
  nx819jUfsLog (buf);
  if (gNx819jFwUtrl && !(gNx819jFwUtrl & 0xfffULL)) {
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress (gNx819jFwUtrl, 4096, kIODirectionInOut);
    if (md) {
      IOMemoryMap *mm = md->map (kIOMapAnywhere);
      if (mm) {
        const volatile uint32_t *w = reinterpret_cast<const volatile uint32_t *> (mm->getVirtualAddress ());
        snprintf (buf, sizeof (buf),
          "[nx-ufs] fw-utrd0: %08x %08x %08x %08x %08x %08x %08x %08x\\n",
          w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
        nx819jUfsLog (buf);
        mm->release ();
      }
      md->release ();
    }
  }
  OSSharedPtr<IOMemoryMap> smMap;
  uintptr_t sm = mapPhys (0x02e00000ULL, 0x100000, smMap);
  if (sm) {
    uint32_t id1 = read32 (sm, 0x24);
    unsigned pages = 1U << (((id1 >> 28) & 7U) + 1U);
    uint32_t smr2 = read32 (sm, 0x808), s2cr2 = read32 (sm, 0xc08);
    unsigned b = s2cr2 & 255U;
    uintptr_t cb = sm + (pages + b) * 4096ULL;
    snprintf (buf, sizeof (buf),
      "[nx-ufs] smmu-pre: scr0=%08x smr2=%08x s2cr2=%08x b=%u cbar=%08x cba2r=%08x sctlr=%08x\\n",
      read32 (sm, 0x00), smr2, s2cr2, b, read32 (sm, 0x1000 + 4 * b), read32 (sm, 0x1800 + 4 * b),
      read32 (cb, 0x00));
    nx819jUfsLog (buf);
  }
}
static void nx819jUfsPrepareLegacyAndWake (uintptr_t hc)
{
  char buf[256];
  nx819jSyncUfsSmmu (gHost.smmu);
  uint32_t cfg = read32 (hc, 0x300);
  if (cfg & 1U) {
    write32 (hc, 0x300, cfg & ~1U);
    __asm__ volatile ("dsb sy" ::: "memory");
    snprintf (buf, sizeof (buf), "[nx-ufs] MCQE cleared: 0x300 %08x -> %08x\\n", cfg, read32 (hc, 0x300));
    nx819jUfsLog (buf);
  }
  /* Disable auto-hibernation (AHIT @ 0x18) and interrupt aggregation (UTRIACR @ 0x4c). */
  uint32_t ahitBefore = read32 (hc, 0x18);
  if (ahitBefore) {
    write32 (hc, 0x18, 0);
    __asm__ volatile ("dsb sy" ::: "memory");
  }
  uint32_t iacrBefore = read32 (hc, 0x4c);
  write32 (hc, 0x4c, 0);
  __asm__ volatile ("dsb sy" ::: "memory");
  /* Check live M-PHY TX_FSM_STATE (0x00410000): 1 = HIBERN8! Wake via DME_HIBERNATE_EXIT (0x18)! */
  uint32_t txBefore = 0xffffffffU, txAfter = 0xffffffffU, a2 = 0, isv = 0, hrc = 0;
  uint32_t rc1 = nx819jUicCmd (hc, 0x01U, 0x00410000U, &a2, &txBefore, &isv);
  txAfter = txBefore;
  if (rc1 == 0U && txBefore == 1U) {
    hrc = nx819jUicCmd (hc, 0x18U, 0U, &a2, nullptr, &isv); /* DME_HIBERNATE_EXIT = 0x18! */
    (void) nx819jUicCmd (hc, 0x01U, 0x00410000U, nullptr, &txAfter, nullptr);
  }
  snprintf (buf, sizeof (buf),
    "[nx-ufs] wake: ahit=%08x iacr=%08x->%08x tx_rc=%x tx=%u->%u hib8x_rc=%x is=%08x hcs=%08x\\n",
    ahitBefore, iacrBefore, read32 (hc, 0x4c), rc1, txBefore, txAfter, hrc, isv, read32 (hc, 0x30));
  nx819jUfsLog (buf);
}
static bool hostBringUp (const char **why)
{"""
            if helper_anchor not in txt:
                raise RuntimeError(f"Could not find hostBringUp in {nufs_cpp}")
            txt = txt.replace(helper_anchor, helper_code, 1)

            pre_anchor = '  if (gRootDiagnosticEnabled) {\n    gRootDiagnostic.cap = read32 (gHost.hc, 0x00);'
            pre_new = '  nx819jUfsLogPreTakeover (gHost.hc);\n  if (gRootDiagnosticEnabled) {\n    gRootDiagnostic.cap = read32 (gHost.hc, 0x00);'
            if pre_anchor not in txt:
                raise RuntimeError(f"Could not find gRootDiagnostic.cap in {nufs_cpp}")
            txt = txt.replace(pre_anchor, pre_new, 1)

            wake_anchor = '  hostSlotsUpgrade (regionSlots, entries, wide);\n  if (!hostStartQueue (why)) return false;'
            wake_new = '  nx819jUfsPrepareLegacyAndWake (gHost.hc);\n  hostSlotsUpgrade (regionSlots, entries, wide);\n  if (!hostStartQueue (why)) return false;'
            if wake_anchor not in txt:
                raise RuntimeError(f"Could not find hostStartQueue in {nufs_cpp}")
            txt = txt.replace(wake_anchor, wake_new, 1)
        nufs_cpp.write_text(txt)
    print(f"[stage2] Patched ShengUfs for SM8975 -> {ufs_dir}")


def patch_gop_framebuffer_dir(gop_dir: Path) -> None:
    """Allow NativeLegacyDisplay to publish primary GOP display even when NX819J early text console left v_display=0."""
    nld = gop_dir / "NativeLegacyDisplay.cpp"
    if not nld.is_file():
        return
    txt = nld.read_text()
    old = "primary=video.v_display==1;"
    new = "primary=(video.v_display==1 || video.v_display==0);"
    if old in txt:
        nld.write_text(txt.replace(old, new, 1))
        print(f"[stage2] Patched GopFramebuffer primary display check -> {nld}")


def patch_armcpu_espi_dir(armcpu_dir: Path) -> None:
    """Add ARM GICv3.1 Extended SPI (ESPI, INTID 4096..5119) support to ArmCpu.cpp for SM8975 GPU/UFS/Touch IRQs."""
    cpp = armcpu_dir / "ArmCpu.cpp"
    if not cpp.is_file():
        return
    txt = cpp.read_text()
    changed = False

    # CRITICAL GICv3.1 ESPI fix (runs even on cached ArmCpu.cpp that already has gEspiRoutes!):
    # ArmCpu::interrupt() checked `if ((id & 0xffffff) >= 1020) break;` which dropped EVERY ESPI (4096..5119)
    # as spurious WITHOUT dispatching or writing ICC_EOIR1_EL1 — wedging CPU 0 active priority at 0xa0 forever!
    old7 = "    if ((id & 0xffffff) >= 1020) {"
    new7 = (
        "    const uint32_t armcpuRawId = static_cast<uint32_t> (id & 0xffffff);\n"
        "    if ((armcpuRawId >= 1020U && armcpuRawId < 4096U) || armcpuRawId >= 5120U) {"
    )
    if old7 in txt:
        txt = txt.replace(old7, new7, 1)
        changed = True
    elif "armcpuRawId" not in txt:
        raise RuntimeError(f"ArmCpu ESPI patch anchor 7 (ICC_IAR1 spurious check) missing in {cpp}")

    old8 = '  if (id < 1020) { __asm__ volatile ("msr icc_eoir1_el1, %0\\n\\tisb" :: "r" (id) : "memory"); }'
    new8 = '  if (id < 1020 || (id >= 4096 && id < 5120)) { __asm__ volatile ("msr icc_eoir1_el1, %0\\n\\tisb" :: "r" (id) : "memory"); }'
    if old8 in txt:
        txt = txt.replace(old8, new8, 1)
        changed = True

    if "gEspiRoutes" in txt:
        if changed:
            cpp.write_text(txt)
            print(f"[stage2] Patched ArmCpu GICv3.1 ESPI IAR1/EOIR1 dispatch -> {cpp}")
        return

    old1 = """static ArmCpuSpi gSpi[ARMCPU_SPI_SLOTS];
static uint32_t gSpiRoutes[1024];"""
    new1 = """static ArmCpuSpi gSpi[ARMCPU_SPI_SLOTS];
static uint32_t gSpiRoutes[1024];
static uint32_t gEspiRoutes[1024];
static inline unsigned armcpuEspiCount (uintptr_t dist)
{
  const uint32_t typer = read32 (dist, 4);
  return (typer & 0x100U) ? ((((typer >> 27) & 31U) + 1U) * 32U) : 0U;
}
static inline uint32_t *armcpuRoutePtr (uint32_t intid)
{
  if (intid >= 32U && intid < 1024U) { return &gSpiRoutes[intid]; }
  if (intid >= 4096U && intid < 5120U) { return &gEspiRoutes[intid - 4096U]; }
  return nullptr;
}"""
    if old1 not in txt:
        raise RuntimeError(f"ArmCpu ESPI patch anchor 1 missing in {cpp}")
    txt = txt.replace(old1, new1, 1)

    old2 = """  if (intid < 32 || intid >= 1024) { return false; }
  uint32_t routes = __atomic_load_n (&gSpiRoutes[intid], __ATOMIC_ACQUIRE);"""
    new2 = """  uint32_t *rp = armcpuRoutePtr (intid);
  if (rp == nullptr) { return false; }
  uint32_t routes = __atomic_load_n (rp, __ATOMIC_ACQUIRE);"""
    if old2 not in txt:
        raise RuntimeError(f"ArmCpu ESPI patch anchor 2 missing in {cpp}")
    txt = txt.replace(old2, new2, 1)

    old3 = """  for (unsigned id = 32; id < interrupts && id < 1020; id += 32) {
    write32 (dist, 0x180 + id / 8, 0xffffffff);
  }"""
    new3 = """  for (unsigned id = 32; id < interrupts && id < 1020; id += 32) {
    write32 (dist, 0x180 + id / 8, 0xffffffff);
  }
  const unsigned espiCnt = armcpuEspiCount (dist);
  for (unsigned e = 0; e < espiCnt && e < 1024U; e += 32U) {
    write32 (dist, 0x1400U + (e / 32U) * 4U, 0xffffffffU);
  }"""
    if old3 not in txt:
        raise RuntimeError(f"ArmCpu ESPI patch anchor 3 missing in {cpp}")
    txt = txt.replace(old3, new3, 1)

    old4 = """      } else if (intid >= 32 && gDist != 0) {
        armcpu_spi_unhandled = armcpu_spi_unhandled + 1;
        armcpu_spi_unhandled_id = intid;
        write32 (gDist, 0x180 + (intid / 32) * 4, 1U << (intid % 32));"""
    new4 = """      } else if (intid >= 32 && gDist != 0) {
        armcpu_spi_unhandled = armcpu_spi_unhandled + 1;
        armcpu_spi_unhandled_id = intid;
        if (intid >= 4096U && intid < 5120U) {
          const uint32_t e = intid - 4096U;
          write32 (gDist, 0x1400U + (e / 32U) * 4U, 1U << (e % 32U));
        } else if (intid < 1024U) {
          write32 (gDist, 0x180 + (intid / 32) * 4, 1U << (intid % 32));
        }"""
    if old4 not in txt:
        raise RuntimeError(f"ArmCpu ESPI patch anchor 4 missing in {cpp}")
    txt = txt.replace(old4, new4, 1)

    old5 = """  const unsigned interrupts = ((read32 (gDist, 4) & 31) + 1) * 32;
  if (intid < 32 || intid >= 1020 || intid >= interrupts) { return kIOReturnBadArgument; }
  const uint32_t used = __atomic_load_n (&gSpiUsed, __ATOMIC_ACQUIRE);
  for (uint32_t slot = 0; slot < used; slot++) {
    if (gSpi[slot].id == intid) { return kIOReturnExclusiveAccess; }
  }
  if (used >= ARMCPU_SPI_SLOTS) { return kIOReturnNoResources; }
  const uint32_t word = (intid / 32) * 4, bit = 1U << (intid % 32);
  write32 (gDist, 0x180 + word, bit); // ICENABLER while it is reconfigured
  if (!waitClear (gDist, 0, 1U << 31)) { return kIOReturnTimeout; }
  write32 (gDist, 0x80 + word, read32 (gDist, 0x80 + word) | bit); // IGROUPR: group 1 (RAZ/WI if secure owns it)
  write8 (gDist, 0x400 + intid, 0xa0);
  const unsigned cfg = 0xc00 + (intid / 16) * 4, shift = (intid % 16) * 2 + 1;
  write32 (gDist, cfg, (read32 (gDist, cfg) & ~(1U << shift)) | ((edge ? 1U : 0U) << shift));
  write64 (gDist, 0x6000 + 8 * intid, gBootAffinity);
  gSpi[used] = {intid, handler, context, 0};
  __atomic_store_n (&gSpiUsed, used + 1, __ATOMIC_RELEASE);
  __atomic_fetch_or (&gSpiRoutes[intid], 1U << used, __ATOMIC_RELEASE);
  __asm__ volatile ("dsb sy" ::: "memory");
  write32 (gDist, 0x100 + word, bit); // ISENABLER
  if (readback != nullptr) {
    *readback = ((read32 (gDist, 0x80 + word) & bit) ? 1U : 0U) | ((read32 (gDist, 0x100 + word) & bit) ? 2U : 0U) |
                (((read32 (gDist, cfg) >> shift) & 1U) << 2) |
                (static_cast<uint32_t> (read8 (gDist, 0x400 + intid)) << 8);
  }
  if (router != nullptr) { *router = read64 (gDist, 0x6000 + 8 * intid); }"""
    new5 = """  const bool isEspi = (intid >= 4096U && intid < 5120U);
  if (isEspi) {
    const unsigned espiCnt = armcpuEspiCount (gDist);
    if ((intid - 4096U) >= espiCnt) { return kIOReturnBadArgument; }
  } else {
    const unsigned interrupts = ((read32 (gDist, 4) & 31) + 1) * 32;
    if (intid < 32 || intid >= 1020 || intid >= interrupts) { return kIOReturnBadArgument; }
  }
  const uint32_t used = __atomic_load_n (&gSpiUsed, __ATOMIC_ACQUIRE);
  for (uint32_t slot = 0; slot < used; slot++) {
    if (gSpi[slot].id == intid) { return kIOReturnExclusiveAccess; }
  }
  if (used >= ARMCPU_SPI_SLOTS) { return kIOReturnNoResources; }
  const uint32_t idx = isEspi ? (intid - 4096U) : intid;
  const uint32_t word = (idx / 32U) * 4U, bit = 1U << (idx % 32U);
  const uint32_t igrpReg  = (isEspi ? 0x1000U : 0x0080U) + word;
  const uint32_t isenaReg = (isEspi ? 0x1200U : 0x0100U) + word;
  const uint32_t icenaReg = (isEspi ? 0x1400U : 0x0180U) + word;
  const uint32_t iprioReg = (isEspi ? 0x2000U : 0x0400U) + idx;
  const unsigned cfg      = (isEspi ? 0x3000U : 0x0c00U) + (idx / 16U) * 4U;
  const unsigned shift    = (idx % 16U) * 2U + 1U;
  const uint32_t iroutReg = (isEspi ? 0x8000U : 0x6000U) + 8U * idx;
  write32 (gDist, icenaReg, bit); // ICENABLER while it is reconfigured
  if (!waitClear (gDist, 0, 1U << 31)) { return kIOReturnTimeout; }
  write32 (gDist, igrpReg, read32 (gDist, igrpReg) | bit); // IGROUPR: group 1
  write8 (gDist, iprioReg, 0xa0);
  write32 (gDist, cfg, (read32 (gDist, cfg) & ~(1U << shift)) | ((edge ? 1U : 0U) << shift));
  write64 (gDist, iroutReg, gBootAffinity);
  gSpi[used] = {intid, handler, context, 0};
  __atomic_store_n (&gSpiUsed, used + 1, __ATOMIC_RELEASE);
  __atomic_fetch_or (armcpuRoutePtr (intid), 1U << used, __ATOMIC_RELEASE);
  __asm__ volatile ("dsb sy" ::: "memory");
  write32 (gDist, isenaReg, bit); // ISENABLER
  if (readback != nullptr) {
    *readback = ((read32 (gDist, igrpReg) & bit) ? 1U : 0U) | ((read32 (gDist, isenaReg) & bit) ? 2U : 0U) |
                (((read32 (gDist, cfg) >> shift) & 1U) << 2) |
                (static_cast<uint32_t> (read8 (gDist, iprioReg)) << 8);
  }
  if (router != nullptr) { *router = read64 (gDist, iroutReg); }"""
    if old5 not in txt:
        raise RuntimeError(f"ArmCpu ESPI patch anchor 5 missing in {cpp}")
    txt = txt.replace(old5, new5, 1)

    old6 = """extern "C" IOReturn armcpu_spi_share (uint32_t intid, void (*handler) (void *), void *context)
{
  if (gDist == 0 || !armcpu_gic_ready || handler == nullptr || intid < 32 || intid >= 1020) { return kIOReturnBadArgument; }
  IOLock *lock = spiRegistrationLock ();
  if (lock == nullptr) { return kIOReturnNoResources; }
  IOLockLock (lock);
  const uint32_t used = __atomic_load_n (&gSpiUsed, __ATOMIC_ACQUIRE);
  bool found = false; IOReturn result = kIOReturnSuccess;
  for (uint32_t slot = 0; slot < used; ++slot) {
    if (gSpi[slot].id != intid) { continue; }
    found = true;
    if (gSpi[slot].handler == handler && gSpi[slot].context == context) { IOLockUnlock (lock); return kIOReturnSuccess; }
  }
  if (!found) { result = spiAttachUnlocked (intid, false, handler, context, nullptr, nullptr); }
  else if (read32 (gDist, 0xc00 + (intid / 16) * 4) & (2U << ((intid % 16) * 2))) { result = kIOReturnBadArgument; }
  else if (used >= ARMCPU_SPI_SLOTS) { result = kIOReturnNoResources; }
  else {
    gSpi[used] = {intid, handler, context, 0};
    __atomic_store_n (&gSpiUsed, used + 1, __ATOMIC_RELEASE);
    __atomic_fetch_or (&gSpiRoutes[intid], 1U << used, __ATOMIC_RELEASE);
  }
  IOLockUnlock (lock); return result;
}

// Usable from primary IRQ context; no lock, allocation or serial-engine access.
extern "C" IOReturn armcpu_spi_mask (uint32_t intid, bool masked)
{
  if (!gDist || !armcpu_gic_ready || intid < 32 || intid >= 1020) { return kIOReturnNotReady; }
  if (!__atomic_load_n (&gSpiRoutes[intid], __ATOMIC_ACQUIRE)) { return kIOReturnNotFound; }
  write32 (gDist, (masked ? 0x180U : 0x100U) + (intid / 32) * 4, 1U << (intid % 32));
  __asm__ volatile ("dsb sy" ::: "memory");
  return kIOReturnSuccess;
}"""
    new6 = """extern "C" IOReturn armcpu_spi_share (uint32_t intid, void (*handler) (void *), void *context)
{
  const bool isEspi = (intid >= 4096U && intid < 5120U);
  if (gDist == 0 || !armcpu_gic_ready || handler == nullptr || (!isEspi && (intid < 32 || intid >= 1020))) { return kIOReturnBadArgument; }
  IOLock *lock = spiRegistrationLock ();
  if (lock == nullptr) { return kIOReturnNoResources; }
  IOLockLock (lock);
  const uint32_t used = __atomic_load_n (&gSpiUsed, __ATOMIC_ACQUIRE);
  bool found = false; IOReturn result = kIOReturnSuccess;
  for (uint32_t slot = 0; slot < used; ++slot) {
    if (gSpi[slot].id != intid) { continue; }
    found = true;
    if (gSpi[slot].handler == handler && gSpi[slot].context == context) { IOLockUnlock (lock); return kIOReturnSuccess; }
  }
  const uint32_t idx = isEspi ? (intid - 4096U) : intid;
  const uint32_t cfgReg = (isEspi ? 0x3000U : 0x0c00U) + (idx / 16U) * 4U;
  if (!found) { result = spiAttachUnlocked (intid, false, handler, context, nullptr, nullptr); }
  else if (read32 (gDist, cfgReg) & (2U << ((idx % 16U) * 2U))) { result = kIOReturnBadArgument; }
  else if (used >= ARMCPU_SPI_SLOTS) { result = kIOReturnNoResources; }
  else {
    gSpi[used] = {intid, handler, context, 0};
    __atomic_store_n (&gSpiUsed, used + 1, __ATOMIC_RELEASE);
    __atomic_fetch_or (armcpuRoutePtr (intid), 1U << used, __ATOMIC_RELEASE);
  }
  IOLockUnlock (lock); return result;
}

// Usable from primary IRQ context; no lock, allocation or serial-engine access.
extern "C" IOReturn armcpu_spi_mask (uint32_t intid, bool masked)
{
  uint32_t *rp = armcpuRoutePtr (intid);
  if (!gDist || !armcpu_gic_ready || rp == nullptr) { return kIOReturnNotReady; }
  if (!__atomic_load_n (rp, __ATOMIC_ACQUIRE)) { return kIOReturnNotFound; }
  const bool isEspi = (intid >= 4096U && intid < 5120U);
  const uint32_t idx = isEspi ? (intid - 4096U) : intid;
  const uint32_t regBase = isEspi ? (masked ? 0x1400U : 0x1200U) : (masked ? 0x0180U : 0x0100U);
  write32 (gDist, regBase + (idx / 32U) * 4U, 1U << (idx % 32U));
  __asm__ volatile ("dsb sy" ::: "memory");
  return kIOReturnSuccess;
}"""
    if old6 not in txt:
        raise RuntimeError(f"ArmCpu ESPI patch anchor 6 missing in {cpp}")
    txt = txt.replace(old6, new6, 1)

    cpp.write_text(txt)
    print(f"[stage2] Patched ArmCpu GICv3.1 ESPI (INTID 4096..5119 + IAR1/EOIR1 dispatch) -> {cpp}")


def patch_fileset_layout(layout_py: Path) -> None:
    """Allow __DATA_CONST to borrow free 16K pages from __PRELINK_TEXT tail,
    map 8-byte __LASTDATA_CONST to exact 4K pages, and allow __DATA to borrow
    free 16K pages from the empty __TEXT_EXEC..__DATA gap so Stage-2 iPhone17,2 fits cleanly."""
    if not layout_py.is_file():
        return
    txt = layout_py.read_text()
    changed = False

    marker_dc = "# [nx819j-data-const-headroom]"
    if marker_dc not in txt:
        old_dc = """        const = self.roots['__DATA_CONST']
        self.reserve('__DATA_CONST', const['va'])
        self.reserve('__LASTDATA_CONST', align(self.end('__DATA_CONST')))"""
        new_dc = """        const = self.roots['__DATA_CONST']
        # [nx819j-data-const-headroom]
        first_kext_const = min(
            (b for b, e in self.occupied if const['va'] <= b < const['va'] + const['size']),
            default=const['va'] + const['size'],
        )
        dc_used = self.used('__DATA_CONST')
        ldc_used = self.used('__LASTDATA_CONST')
        dc_span = align(dc_used, PAGE)
        ldc_span = max(0x1000, align(ldc_used, 0x1000))
        if const['va'] + dc_span + ldc_span > first_kext_const:
            pt = self.roots.get('__PRELINK_TEXT')
            if pt and pt['va'] + pt['size'] == const['va']:
                pt_used_end = max(
                    [pt['va']]
                    + [e for b, e in self.occupied if pt['va'] <= b < const['va']]
                    + ([self.end('__TEXT')] if '__TEXT' in self.placements else [])
                )
                pt_tail_free = (const['va'] - align(pt_used_end, PAGE))
                need_shift = align((const['va'] + dc_span + ldc_span) - first_kext_const, PAGE)
                shift = min(max(0, pt_tail_free), max(0, need_shift))
                if shift:
                    pt['size'] -= shift
                    pt['filesize'] -= shift
                    const['va'] -= shift
                    const['fileoff'] -= shift
                    const['size'] += shift
                    const['filesize'] += shift
                    print(f"[fileset_layout] Borrowed {shift:#x} B from __PRELINK_TEXT tail -> __DATA_CONST@{const['va']:#x}", flush=True)
        self.mapped['__DATA_CONST'] = min(self.segment('__DATA_CONST')['size'], dc_span)
        self.mapped['__LASTDATA_CONST'] = min(self.segment('__LASTDATA_CONST')['size'], ldc_span)
        self.reserve('__DATA_CONST', const['va'])
        self.reserve('__LASTDATA_CONST', align(self.end('__DATA_CONST')))
        print(
            f"[fileset_layout] __DATA_CONST={self.placements['__DATA_CONST']:#x}..{self.end('__DATA_CONST'):#x} "
            f"(used={dc_used:#x}), __LASTDATA_CONST={self.placements['__LASTDATA_CONST']:#x}..{self.end('__LASTDATA_CONST'):#x} "
            f"(used={ldc_used:#x}), first_kext_const={first_kext_const:#x}",
            flush=True,
        )"""
        if old_dc not in txt:
            raise RuntimeError(f"Could not locate __DATA_CONST placement block in {layout_py}")
        txt = txt.replace(old_dc, new_dc, 1)
        changed = True

    marker_data = "# [nx819j-data-seg-headroom]"
    if marker_data not in txt:
        old_data = "        self.reserve('__DATA', self.roots['__DATA']['va'])"
        new_data = """        # [nx819j-data-seg-headroom]
        data = self.roots['__DATA']
        first_kext_data = min(
            (b for b, e in self.occupied if data['va'] <= b < data['va'] + data['size']),
            default=data['va'] + data['size'],
        )
        data_span = self.segment('__DATA')['size']
        if data['va'] + data_span > first_kext_data:
            code_limit = align(max(code_end, self.end('__LAST')), PAGE)
            occ_below = max(
                [code_limit]
                + [e for b, e in self.occupied if code_limit <= b < data['va']]
                + [e for b, e in self.occupied if b < code_limit < e]
            )
            avail_gap = data['va'] - align(occ_below, PAGE)
            need_shift = align((data['va'] + data_span) - first_kext_data, PAGE)
            shift = min(max(0, avail_gap), max(0, need_shift))
            if shift:
                data['va'] -= shift
                data['fileoff'] -= shift
                data['size'] += shift
                data['filesize'] += shift
                print(
                    f"[fileset_layout] Borrowed {shift:#x} B from __TEXT_EXEC..__DATA gap -> "
                    f"__DATA@{data['va']:#x} (span={data_span:#x}, first_kext_data={first_kext_data:#x})",
                    flush=True,
                )
        self.reserve('__DATA', data['va'])
        print(
            f"[fileset_layout] __DATA={self.placements['__DATA']:#x}..{self.end('__DATA'):#x} "
            f"(span={data_span:#x}), first_kext_data={first_kext_data:#x}",
            flush=True,
        )"""
        if old_data not in txt:
            raise RuntimeError(f"Could not locate __DATA placement line in {layout_py}")
        txt = txt.replace(old_data, new_data, 1)
        changed = True

    if changed:
        layout_py.write_text(txt)
        print(f"[stage2] Patched fileset_layout.py headroom -> {layout_py}")


def patch_fileset_segmented(seg_py: Path) -> None:
    """Keep root section sizes clamped within their parent segment when __PRELINK_TEXT shrinks."""
    if not seg_py.is_file():
        return
    txt = seg_py.read_text()
    marker = "# [nx819j-clamp-sect-size]"
    if marker in txt:
        return
    old = """                    if fileoff:
                        struct.pack_into('<I', blob, s+48, fileoff+delta)"""
    new = """                    if fileoff:
                        struct.pack_into('<I', blob, s+48, fileoff+delta)
                    # [nx819j-clamp-sect-size]
                    sect_size, = struct.unpack_from('<Q', blob, s+40)
                    max_sect = (segment['va'] + segment['size']) - (address + delta)
                    if sect_size > max_sect:
                        struct.pack_into('<Q', blob, s+40, max_sect)"""
    if old not in txt:
        raise RuntimeError(f"Could not locate patch_headers section loop in {seg_py}")
    seg_py.write_text(txt.replace(old, new, 1))
    print(f"[stage2] Patched fileset_segmented.py section clamp -> {seg_py}")


class ChunkStream(io.RawIOBase):
    """Stream adapter over userdata.disk_blocks(dmg, size) for VerifiedRoot manifest.make()."""

    def __init__(self, gen):
        self._gen = iter(gen)
        self._buf = memoryview(b"")
        self._pos = 0

    def readable(self) -> bool:
        return True

    def readinto(self, b) -> int:
        out = memoryview(b)
        written = 0
        while written < len(out):
            if self._pos >= len(self._buf):
                try:
                    nxt = next(self._gen)
                except StopIteration:
                    break
                self._buf = memoryview(nxt)
                self._pos = 0
            take = min(len(out) - written, len(self._buf) - self._pos)
            out[written : written + take] = self._buf[self._pos : self._pos + take]
            self._pos += take
            written += take
        return written


def read_dbr_apfs_uuid(unixnu_root: Path, dbr_path: Path) -> str:
    sys.path.insert(0, str(unixnu_root / "drivers/DarwinBoot/Test"))
    import packed_ramdisk

    blob = dbr_path.read_bytes()
    logical, extents = packed_ramdisk.regions(blob)
    with tempfile.TemporaryDirectory(prefix="dbr-uuid-") as td:
        raw_img = Path(td) / "seed.raw"
        mnt = Path(td) / "mnt"
        mnt.mkdir()
        with raw_img.open("wb") as f:
            f.truncate(logical)
            for off, data in extents:
                f.seek(off)
                f.write(data)
        att = plistlib.loads(
            subprocess.check_output(
                ["hdiutil", "attach", "-imagekey", "diskimage-class=CRawDiskImage", "-readonly", "-nobrowse", "-mountpoint", str(mnt), "-plist", str(raw_img)]
            )
        )
        dev = att["system-entities"][0]["dev-entry"]
        try:
            info = plistlib.loads(subprocess.check_output(["diskutil", "info", "-plist", str(mnt)]))
            vol_uuid = info.get("VolumeUUID") or info.get("APFSVolumeUUID")
            if not vol_uuid:
                raise RuntimeError(f"Missing VolumeUUID in diskutil info: {info}")
            return str(vol_uuid).upper()
        finally:
            subprocess.run(["hdiutil", "detach", dev], capture_output=True)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--unixnu-root", type=Path, required=True)
    ap.add_argument("--device-dir", type=Path, required=True)
    ap.add_argument("--out-root", type=Path, required=True)
    ap.add_argument("--vroot-export", type=Path, required=True)
    ap.add_argument("--os-profile", default="ios-27.0.1-24A446")
    args = ap.parse_args()

    unixnu_root = args.unixnu_root.resolve()
    device_dir = args.device_dir.resolve()
    out_root = args.out_root.resolve()
    vroot_export = args.vroot_export.resolve()
    vroot_export.mkdir(parents=True, exist_ok=True)

    stage2_cache = unixnu_root / "out/nx819j-stage2"
    stage2_cache.mkdir(parents=True, exist_ok=True)

    # 1. Fetch UniXNU-sheng reference glue & ShengUfs driver
    sheng_tmp = Path("/tmp/unixnu-sheng-ref")
    if not sheng_tmp.is_dir():
        run(["git", "clone", "--depth", "1", "https://github.com/UniXNU/UniXNU-sheng.git", sheng_tmp])

    pkg_dst = device_dir / "package"
    pkg_dst.mkdir(parents=True, exist_ok=True)
    for f in (sheng_tmp / "package").iterdir():
        if f.is_file():
            txt_bytes = f.read_bytes()
            if f.name == "SourceStorage.cpp":
                txt_bytes = txt_bytes.replace(b'"userdata"', b'"ios_userdata"')
            (pkg_dst / f.name).write_bytes(txt_bytes)

    # Also copy sheng's legacy-display-24A446.json template for method names/diversities
    scripts_dst = device_dir / "scripts"
    scripts_dst.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(
        sheng_tmp / "scripts/legacy-display-24A446.json",
        scripts_dst / "legacy-display-24A446-ipad.json",
    )

    ufs_dst = device_dir / "drivers/ShengUfs"
    if not (ufs_dst / "NativeUfs.cpp").is_file():
        ufs_dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.rmtree(ufs_dst, ignore_errors=True)
        run(["git", "clone", "--depth", "1", "https://github.com/UniXNU/ShengUfs.git", ufs_dst])
    elif (ufs_dst / ".git").exists():
        subprocess.run(["git", "-C", str(ufs_dst), "checkout", "--", "."], check=False)

    ufs_targets = [
        out_root / "tree/drivers/ShengUfs",
        unixnu_root / "drivers/ShengUfs",
        *sorted((unixnu_root / "out/feeds").glob("ShengUfs-*")),
    ]
    # Reset cached ShengUfs copies to pristine upstream before applying the latest SM8975 patches
    for td in ufs_targets:
        if td.is_dir() and td.resolve() != ufs_dst.resolve():
            for fn in ("GccUfs.h", "SmmuTakeover.h", "RootLayout.h", "RootQueue.h", "NativeUfs.cpp"):
                src_f = ufs_dst / fn
                dst_f = td / fn
                if src_f.is_file() and dst_f.is_file():
                    shutil.copyfile(src_f, dst_f)

    patch_sheng_ufs_dir(ufs_dst)
    for td in ufs_targets:
        patch_sheng_ufs_dir(td)

    for gop_dir in (
        out_root / "tree/drivers/GopFramebuffer",
        unixnu_root / "drivers/GopFramebuffer",
        *sorted((unixnu_root / "out/feeds").glob("GopFramebuffer-*")),
    ):
        patch_gop_framebuffer_dir(gop_dir)

    armcpu_patched = False
    for armcpu_dir in (
        out_root / "tree/drivers/ArmCpu",
        unixnu_root / "drivers/ArmCpu",
        *sorted((unixnu_root / "out/feeds").glob("ArmCpu-*")),
    ):
        before = (armcpu_dir / "ArmCpu.cpp").read_text() if (armcpu_dir / "ArmCpu.cpp").is_file() else ""
        patch_armcpu_espi_dir(armcpu_dir)
        after = (armcpu_dir / "ArmCpu.cpp").read_text() if (armcpu_dir / "ArmCpu.cpp").is_file() else ""
        if before != after:
            armcpu_patched = True
    if armcpu_patched:
        for stale in (out_root / "tree/build/arm-cpu", out_root / "tree/build/ArmCpu"):
            if stale.is_dir():
                shutil.rmtree(stale, ignore_errors=True)
                print(f"[stage2] Cleared stale ArmCpu build cache -> {stale}")

    for flp in (
        unixnu_root / "kits/XnuPrelink/fileset_layout.py",
        out_root / "tree/kits/XnuPrelink/fileset_layout.py",
        *sorted((unixnu_root / "out/feeds").glob("XnuPrelink-*/fileset_layout.py")),
    ):
        patch_fileset_layout(flp)
    for fsp in (
        unixnu_root / "kits/XnuPrelink/fileset_segmented.py",
        out_root / "tree/kits/XnuPrelink/fileset_segmented.py",
        *sorted((unixnu_root / "out/feeds").glob("XnuPrelink-*/fileset_segmented.py")),
    ):
        patch_fileset_segmented(fsp)

    # Keep out_root/tree/kits/* and out_root/tree/scripts/* as symlinks so tree.assemble() can unlink & refresh them!
    for kit_name in ("nx819j", "sheng"):
        kit_link = out_root / "tree/kits" / kit_name
        if kit_link.is_dir() and not kit_link.is_symlink():
            shutil.rmtree(kit_link)
        if not kit_link.exists() and not kit_link.is_symlink():
            kit_link.parent.mkdir(parents=True, exist_ok=True)
            kit_link.symlink_to(pkg_dst)
    for sf in list(scripts_dst.glob("*.py")) + list(scripts_dst.glob("*.json")):
        dst_sf = out_root / "tree/scripts" / sf.name
        if dst_sf.exists() or dst_sf.is_symlink():
            dst_sf.unlink()
        dst_sf.parent.mkdir(parents=True, exist_ok=True)
        dst_sf.symlink_to(sf)

    # 2. Load UniXNU context & IPSW helper
    sys.path.insert(0, str(unixnu_root / "scripts"))
    from unixnu import cli as u_cli, ipsw as u_ipsw, userdata as u_userdata

    top = u_cli.parser()
    parsed = top.parse_args(["status", "--os", args.os_profile, "-D", str(device_dir)])
    from unixnu.config import Context
    ctx = Context(parsed)
    source = u_ipsw.Ipsw(ctx)
    sys.path.insert(0, str(scripts_dst))
    import port_24a446_iphone17
    port_24a446_iphone17.ensure_ipad_kc(unixnu_root, unixnu_root / "out/ipsw/24A446-ipad17/kernelcache.decompressed")

    # 3. RSA-3072 Owner Keypair + VerifiedRoot policies + .vroot block hash tables!
    priv_key = stage2_cache / "owner-vroot-rsa3072.pem"
    pub_key = stage2_cache / "owner-vroot-rsa3072.pub.pem"
    if not priv_key.is_file() or not pub_key.is_file():
        run(["openssl", "genrsa", "-f4", "-out", priv_key, "3072"])
        run(["openssl", "rsa", "-in", priv_key, "-pubout", "-out", pub_key])

    vroot_tool_dir = out_root / "tree/kits/VerifiedRoot/tools"
    if not vroot_tool_dir.is_dir():
        found_vr = [p for p in [unixnu_root / "kits/VerifiedRoot/tools", *sorted((unixnu_root / "out/feeds").glob("VerifiedRoot-*/tools"))] if p.is_dir()]
        vroot_tool_dir = found_vr[0]
    sys.path.insert(0, str(vroot_tool_dir))
    import manifest as vr_manifest

    vroot_cache = stage2_cache / "verified-root-24A446"
    tree_vroot = out_root / "tree/build/verified-root-24A446"
    os_dmg_cached = None

    for win_name, comp_name, uuid_key, sha_key in (
        ("OS", "OS", "os_volume_uuid", "os_image_sha256"),
        ("SystemOS", "Cryptex1,SystemOS", "systemos_volume_uuid", "systemos_image_sha256"),
    ):
        vol_uuid = ctx.board["root"][uuid_key]
        expected_sha = ctx.board["root"][sha_key]
        w_cache = vroot_cache / win_name
        hdr_file = w_cache / "manifest.header.bin"
        ver_file = w_cache / "verification.json"
        hsh_file = w_cache / "hashes.bin"
        key_file = w_cache / "trusted-key.bin"

        valid_cached = False
        if hdr_file.is_file() and ver_file.is_file() and hsh_file.is_file() and key_file.is_file():
            rec = json.loads(ver_file.read_text())
            if rec.get("image_sha256") == expected_sha and rec.get("volume_uuid") == vol_uuid.upper():
                print(f"[stage2] Reusing cached VerifiedRoot policy + hashes for {win_name}")
                valid_cached = True

        if not valid_cached:
            print(f"[stage2] Computing VerifiedRoot policy & block hashes for {win_name} ({comp_name})...")
            dmg_path = source.disk_image(comp_name)
            if win_name == "OS":
                os_dmg_cached = dmg_path
            raw_sz = u_userdata.image_size(dmg_path)
            w_cache.mkdir(parents=True, exist_ok=True)
            stream = ChunkStream(u_userdata.disk_blocks(dmg_path, raw_sz))
            m_rec = vr_manifest.make(stream, raw_sz, priv_key, pub_key, vol_uuid, 1, w_cache)
            if m_rec["image_sha256"] != expected_sha:
                raise RuntimeError(f"{win_name} sha256 mismatch: got {m_rec['image_sha256']}, expected {expected_sha}")
            full_manifest = (w_cache / "manifest.bin").read_bytes()
            hdr_file.write_bytes(full_manifest[:544])
            (w_cache / "manifest.bin").unlink(missing_ok=True)  # keep cache compact; header + hashes.bin suffice!
            ver_record = {
                "image_bytes": m_rec["image_bytes"],
                "blocks_verified": m_rec["block_count"],
                "image_sha256": m_rec["image_sha256"],
                "volume_uuid": m_rec["volume_uuid"],
                "generation": m_rec["generation"],
                "trusted_key_sha256": m_rec["trusted_key_sha256"],
                "hash_table_sha256": m_rec["hash_table_sha256"],
                "real_c_signature_and_block_verification": True,
                "original_image_modified": False,
            }
            ver_file.write_text(json.dumps(ver_record, indent=2) + "\n")

        # Install header + key + verification into tree/build/verified-root-24A446/<win_name>
        dst_w = tree_vroot / win_name
        dst_w.mkdir(parents=True, exist_ok=True)
        for fn in ("manifest.header.bin", "trusted-key.bin", "verification.json"):
            shutil.copyfile(w_cache / fn, dst_w / fn)

        # Export .vroot + metadata for local Windows SHNGROOT assembly!
        exp_w = vroot_export / win_name
        exp_w.mkdir(parents=True, exist_ok=True)
        for fn in ("manifest.header.bin", "trusted-key.bin", "verification.json"):
            shutil.copyfile(w_cache / fn, exp_w / fn)
        shutil.copyfile(hsh_file, vroot_export / f"{win_name}.vroot")

    # 4. Generate/reuse cached 42 GiB APFS Data seed (data-skip-setup.dbr) & read its APFS VolumeUUID!
    seed_skip = stage2_cache / "data-skip-setup-42g.dbr"
    seed_meta = stage2_cache / "data-skip-setup-42g.json"
    if not seed_skip.is_file() or not seed_meta.is_file():
        print("[stage2] Creating first-install 42 GiB APFS Data seed (skip-setup + no-auto-dim)...")
        if os_dmg_cached is None:
            os_dmg_cached = source.disk_image("OS")
        with tempfile.TemporaryDirectory(prefix="os-mnt-") as td:
            mnt = Path(td) / "os"
            mnt.mkdir()
            att = plistlib.loads(
                subprocess.check_output(
                    ["hdiutil", "attach", "-readonly", "-nobrowse", "-mountpoint", str(mnt), "-plist", str(os_dmg_cached)]
                )
            )
            dev = att["system-entities"][0]["dev-entry"]
            base_dbr = Path(td) / "data-base.dbr"
            try:
                run(["python3", unixnu_root / "scripts/make-data-seed.py", mnt, base_dbr, "--gib", "42", "--build", "24A446", "--skip-setup"])
            finally:
                subprocess.run(["hdiutil", "detach", dev], capture_output=True)
            seed_skip.unlink(missing_ok=True)
            run(["python3", unixnu_root / "scripts/seed-data-skip-setup.py", base_dbr, seed_skip, "--no-auto-dim", "--build=24A446"])
        data_uuid = read_dbr_apfs_uuid(unixnu_root, seed_skip)
        seed_meta.write_text(json.dumps({"data_volume_uuid": data_uuid, "sha256": hashlib.sha256(seed_skip.read_bytes()).hexdigest()}, indent=2) + "\n")
    else:
        data_uuid = json.loads(seed_meta.read_text())["data_volume_uuid"]

    print(f"[stage2] Persistent Data seed ready: UUID={data_uuid} ({seed_skip.stat().st_size} B)")
    shutil.copyfile(seed_skip, out_root / "data-skip-setup.dbr")
    shutil.copyfile(seed_meta, vroot_export / "data-seed-info.json")

    # Inject exact XNU_OWNER_DATA_VOLUME_UUID into both device defconfig and resolved $OUT_ROOT/config!
    for cfg_file in (device_dir / "configs/nx819j_ios27_defconfig", out_root / ".config"):
        if cfg_file.is_file():
            txt = cfg_file.read_text()
            line = f'CONFIG_XNU_OWNER_DATA_VOLUME_UUID="{data_uuid}"'
            if "CONFIG_XNU_OWNER_DATA_VOLUME_UUID=" in txt:
                txt = re.sub(r'CONFIG_XNU_OWNER_DATA_VOLUME_UUID="[^"]*"', line, txt)
            else:
                txt = txt.rstrip() + "\n" + line + "\n"
            cfg_file.write_text(txt)

    # 5. Bundle unchanged Apple IPSW trustcaches into owner-trust.bundle (cached in stage2_cache)!
    trust_cache = stage2_cache / "owner-trust.bundle"
    trust_out = out_root / "owner-trust.bundle"
    if not (trust_cache.is_file() and trust_cache.stat().st_size > 1024):
        tc_files = []
        for comp in ("StaticTrustCache", "Cryptex1,SystemTrustCache", "Cryptex1,AppTrustCache"):
            try:
                p = source.extract(comp)
                tc_files.append(p)
            except Exception:
                pass
        if not tc_files:
            raise RuntimeError("No TrustCache components extracted from IPSW!")
        run(["python3", unixnu_root / "scripts/bundle-ipsw-trust.py", trust_cache, *tc_files])
        print(f"[stage2] Bundled {len(tc_files)} Apple trust caches -> {trust_cache} ({trust_cache.stat().st_size} B)")
    else:
        print(f"[stage2] Reusing cached Apple owner-trust.bundle ({trust_cache.stat().st_size} B)")

    # 6. If AdrenoMetal gpuaddon.bin + metal-trust.json are staged, prepend the owner Metal trust
    #    module (strictly sorted v2 CDHashes) to the immutable Apple trust modules & stage gpuaddon.bin!
    addon_src = stage2_cache / "gpuaddon.bin"
    metal_trust_src = stage2_cache / "metal-trust.json"
    if addon_src.is_file() and metal_trust_src.is_file():
        mt = json.loads(metal_trust_src.read_text())
        raw_hashes = []
        for k in ("cdhash", "turnip_cdhash", "daemon_cdhash"):
            v = mt.get(k)
            if v:
                raw_hashes.append(bytes.fromhex(v))
        hashes = sorted(set(raw_hashes))
        if not hashes:
            raise RuntimeError(f"metal-trust.json has no CDHashes: {metal_trust_src}")
        orig_data = trust_cache.read_bytes()
        orig_cnt = struct.unpack_from("<I", orig_data, 0)[0]
        orig_offs = struct.unpack_from(f"<{orig_cnt}I", orig_data, 4)
        orig_mods = [
            orig_data[orig_offs[i] : (orig_offs[i + 1] if i + 1 < orig_cnt else len(orig_data))]
            for i in range(orig_cnt)
        ]
        mod_uuid = uuid.uuid5(uuid.NAMESPACE_URL, "org.blu-sharky.adreno-metal:" + "".join(h.hex() for h in hashes))
        own_mod = struct.pack("<I16sI", 2, mod_uuid.bytes, len(hashes)) + b"".join(h + bytes([2, 0, 0, 0]) for h in hashes)
        modules = [own_mod, *orig_mods]
        hdr_bytes = 4 + 4 * len(modules)
        cursor = hdr_bytes
        starts = []
        for m in modules:
            starts.append(cursor)
            cursor += len(m)
        bundle = struct.pack(f"<{1 + len(modules)}I", len(modules), *starts) + b"".join(modules)
        # Validate identically to DarwinBoot ValidTrustCaches
        for idx in range(len(modules)):
            st = struct.unpack_from("<I", bundle, 4 + 4 * idx)[0]
            en = struct.unpack_from("<I", bundle, 8 + 4 * idx)[0] if idx + 1 < len(modules) else len(bundle)
            if st < hdr_bytes or (st & 3) or en > len(bundle) or en - st < 24 or struct.unpack_from("<I", bundle, st)[0] != 2:
                raise RuntimeError(f"Invalid trust bundle module {idx} (start={st}, end={en})")
            entries = struct.unpack_from("<I", bundle, st + 20)[0]
            if en - st != 24 + entries * 24:
                raise RuntimeError(f"Trust bundle module {idx} length mismatch")
            for ei in range(entries):
                at = st + 24 + ei * 24
                if not 1 <= bundle[at + 20] <= 4 or (ei and bundle[at - 24 : at - 4] >= bundle[at : at + 20]):
                    raise RuntimeError(f"Trust bundle module {idx} entry {ei} invalid or unsorted")
        trust_out.write_bytes(bundle)
        shutil.copyfile(addon_src, out_root / "gpuaddon.bin")
        print(
            f"[stage2] Staged AdrenoMetal gpuaddon.bin ({addon_src.stat().st_size} B) + "
            f"{len(modules)}-module owner-trust.bundle ({len(hashes)} Metal CDHashes, {len(bundle)} B)"
        )
    else:
        shutil.copyfile(trust_cache, trust_out)
        print(f"[stage2] No gpuaddon.bin staged -> copied Apple-only owner-trust.bundle ({trust_out.stat().st_size} B)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
