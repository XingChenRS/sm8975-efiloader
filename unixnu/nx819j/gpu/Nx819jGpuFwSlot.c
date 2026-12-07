// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 XingChenRS <https://github.com/XingChenRS>
// Writable __DATA slot populated locally by tools/inject_gpu_fw.py (never contains vendor blobs in git).
#include "Nx819jGpuFwSlot.h"

__attribute__((used, aligned(64)))
volatile Nx819jGpuFwSlot gNx819jGpuFwSlot = {
    .hdr = {
        .magic = NX819J_GPUFW_MAGIC_STR,
        .capacity = NX819J_GPUFW_CAPACITY,
        .flags = 0u,
    },
    .payload = { 0 },
};
