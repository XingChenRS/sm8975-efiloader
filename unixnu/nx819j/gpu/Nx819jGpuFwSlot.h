// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 XingChenRS <https://github.com/XingChenRS>
// Local-injection firmware container for SM8975 Adreno 850v2 (gen81100_*).
// Keeps proprietary Qualcomm vendor blobs OUT of git while allowing tools/inject_gpu_fw.py
// to pack gen81100_{gmu.bin,sqe.fw,aqe.fw,zap.mbn} directly into kernel.macho before flash.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NX819J_GPUFW_MAGIC_STR   "NX819J_GPUFW_V1"
#define NX819J_GPUFW_FLAG_VALID  (1u << 0)
#define NX819J_GPUFW_CAPACITY    (384u * 1024u)

typedef struct Nx819jGpuFwHeader {
    char     magic[16]; // "NX819J_GPUFW_V1\0"
    uint32_t capacity;  // total payload capacity in bytes (393216)
    uint32_t flags;     // bit0 = populated by tools/inject_gpu_fw.py
    uint32_t gmu_off;
    uint32_t gmu_len;
    uint32_t sqe_off;
    uint32_t sqe_len;
    uint32_t aqe_off;
    uint32_t aqe_len;
    uint32_t zap_off;
    uint32_t zap_len;
    uint32_t reserved[2];
} Nx819jGpuFwHeader;

typedef struct Nx819jGpuFwSlot {
    Nx819jGpuFwHeader hdr;
    uint8_t           payload[NX819J_GPUFW_CAPACITY];
} Nx819jGpuFwSlot;

extern volatile Nx819jGpuFwSlot gNx819jGpuFwSlot;

#ifdef __cplusplus
}
#endif
