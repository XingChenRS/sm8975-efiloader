// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 XingChenRS <https://github.com/XingChenRS>
#pragma once
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <stdint.h>

struct Nx819jHidConfig {
    const char *transport;
    const char *manufacturer;
    const char *product;
    uint32_t vendorId;
    uint32_t productId;
    uint32_t locationId;
    uint32_t primaryUsagePage;
    uint32_t primaryUsage;
    const uint8_t *reportDescriptor;
    uint32_t reportDescriptorLen;
    bool digitizer;
};

extern "C" bool nx819j_hid_ensure_ready(void);
extern "C" IOService *nx819j_hid_create_device(IOService *provider, const Nx819jHidConfig *cfg);
extern "C" bool nx819j_hid_bind_event_driver(IOService *dev, bool installTouchEdge);
extern "C" IOReturn nx819j_hid_handle_report(IOService *dev, IOMemoryDescriptor *report,
                                             uint32_t reportType = 0, IOOptionBits options = 0);
