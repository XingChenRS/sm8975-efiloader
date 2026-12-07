// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 XingChenRS <https://github.com/XingChenRS>
// Shared SM8975 (Hawi) RPMh CMD-DB + apps_rsc DRV-2 (0x18920000, RSC v4.5) active AMC client.
// Used by both Stage-3 Touch (L4B_E0 1.8V, L14B_E0 3.2V) and Stage-4A Adreno 850v2 GPU.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NX819J_CMD_DB_PA        0x81c60000ULL
#define NX819J_CMD_DB_SZ        0x00020000ULL
#define NX819J_RSC_DRV2_PA      0x18920000ULL
#define NX819J_RSC_DRV2_SZ      0x00010000ULL

#define NX819J_CMDDB_SLV_ARC    3u
#define NX819J_CMDDB_SLV_VRM    4u
#define NX819J_CMDDB_SLV_BCM    5u

#define NX819J_VRM_REG_VOLTAGE  0x0u
#define NX819J_VRM_REG_ENABLE   0x4u
#define NX819J_VRM_REG_MODE     0x8u

// PMIC5/PMIC7 LDO/SMPS mode register values (Linux qcom-rpmh-regulator.c)
#define NX819J_PMIC_LDO_MODE_LPM 4u
#define NX819J_PMIC_LDO_MODE_HPM 7u

typedef struct Nx819jRpmhCmd {
    uint32_t addr;
    uint32_t data;
} Nx819jRpmhCmd;

typedef struct Nx819jRpmhResult {
    uint32_t rsc_id;
    uint32_t rsc_cfg;
    uint32_t tcs;
    uint32_t polls;
    uint32_t status;
    uint32_t cmd_sts[4];
    uint32_t step;
} Nx819jRpmhResult;

// Look up an entry by 1..8 char name in AOP cmd-db@0x81c60000.
// Returns 0 on success, negative errno on failure.
int nx819j_cmddb_find(const char *name, uint32_t *outAddr, uint16_t *outSlv,
                      uint8_t *auxBuf, uint32_t auxCap, uint32_t *outAuxLen);

// Send 1..16 commands through an idle ACTIVE TCS of apps_rsc DRV-2 (serialized across threads).
int nx819j_rpmh_send_active(const Nx819jRpmhCmd *cmds, unsigned count,
                            uint32_t waitMask, Nx819jRpmhResult *out);

// Enable a VRM regulator by cmd-db name (e.g. "L4B_E0", "L14B_E0"): sets mV, mode, and enable=1.
int nx819j_rpmh_vrm_enable(const char *name, uint32_t mv, uint32_t mode,
                           uint32_t *outAddr, Nx819jRpmhResult *out);

#ifdef __cplusplus
}
#endif
