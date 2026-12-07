// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 XingChenRS <https://github.com/XingChenRS>
#include <IOKit/IOService.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>

extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" void nx819j_accel_meta_init(void) __asm__("__GLOBAL__sub_I_Nx819jAccelerator.cpp");
extern "C" void nx819j_ramoops_tail_puts(const char *);

class IOAcceleratorES : public IOService {
    OSDeclareAbstractStructors(IOAcceleratorES)
};

class AGXAccelerator : public IOAcceleratorES {
    OSDeclareDefaultStructors(AGXAccelerator)
};
OSDefineMetaClassAndStructors(AGXAccelerator, IOAcceleratorES)
static_assert(sizeof(AGXAccelerator) == 0x88, "24A446 iPhone17,2 IOAcceleratorES extent");

// Called once by the GPU worker after the nonsecure CP fence. Keep the
// instance off the registry until its command queues can accept Metal work.
extern "C" void nx819j_accelerator_start(void) {
    OSReturn rc = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily");
    const OSSymbol *name = OSSymbol::withCString("IOAcceleratorES");
    const OSMetaClass *parent = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    if (name) name->release();
    const unsigned size = parent ? parent->getClassSize() : 0;
    bool initialized = false;
    if (!rc && size == sizeof(IOAcceleratorES)) {
        void *load = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (load) {
            nx819j_accel_meta_init();
            rc = OSMetaClass::postModLoad(load);
            if (!rc && AGXAccelerator::metaClass->getSuperClass() == parent) {
                AGXAccelerator *accelerator = OSTypeAlloc(AGXAccelerator);
                if (accelerator) {
                    initialized = accelerator->init() && accelerator->metaCast(parent);
                    accelerator->release();
                }
            }
        }
    }
    char log[112];
    snprintf(log, sizeof(log), "[nx-gpu] R25 IOAcceleratorES rc=%#x parent=%u instance=%u\n",
             (unsigned)rc, size, (unsigned)initialized);
    nx819j_ramoops_tail_puts(log);
}
