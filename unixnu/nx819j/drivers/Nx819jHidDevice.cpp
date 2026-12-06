// SPDX-License-Identifier: BSD-2-Clause-Patent
// NX819J (SM8975) runtime-adopted IOHIDDevice for iPhone17,2 (iOS 27 24A446, arm64e).
// Zero IOHIDFamily link symbols: adopts live prelinked com.apple.iokit.IOHIDFamily metaclass & vtable
// using build-time extracted 24A446 slot PAC diversities (Nx819jHidSlots.h).
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <ptrauth.h>
#include <stdint.h>
#include <string.h>

#include "Nx819jHidDevice.h"
#include "Nx819jHidSlots.h"

extern kmod_info_t g_kernel_kmod_info;

namespace {

constexpr uint16_t kMetaClassBaseDiversity = 0xcda1;

struct Nx819jHidObj {
    uint8_t familyStorage[NX819J_HID_INSTANCE_SIZE];
    Nx819jHidConfig cfg;
};
static_assert(offsetof(Nx819jHidObj, cfg) == NX819J_HID_INSTANCE_SIZE,
              "Family storage must match 24A446 IOHIDDevice instance size");

const OSMetaClass *gHidMeta = nullptr;
const volatile uint64_t *gLiveHidVtable = nullptr;
uintptr_t gHidC2Addr = 0;
uint64_t gAdoptedHidVtable[NX819J_HID_SLOT_COUNT];
uint32_t gHidReady = 0;

bool canonicalKernelVa(uintptr_t addr) {
    return (addr >> 48) == 0xffffull && (addr & 1u) == 0;
}

template <typename Fn>
Fn hidSlot(unsigned slot) {
    const volatile uint64_t *entryPtr = &gLiveHidVtable[slot];
    const uint16_t div = nx819j_hid_slot_diversity[slot];
    void *resigned = ptrauth_auth_and_resign(
        (void *)(uintptr_t)entryPtr[0],
        ptrauth_key_function_pointer,
        ptrauth_blend_discriminator((void *)(uintptr_t)entryPtr, div),
        ptrauth_key_function_pointer,
        0);
    return reinterpret_cast<Fn>(resigned);
}

void installHidOverride(unsigned slot, void *fn) {
    const uint16_t div = nx819j_hid_slot_diversity[slot];
    void *raw = ptrauth_strip(fn, ptrauth_key_function_pointer);
    void *signedPtr = ptrauth_sign_unauthenticated(
        raw,
        ptrauth_key_function_pointer,
        ptrauth_blend_discriminator((void *)&gAdoptedHidVtable[slot], div));
    gAdoptedHidVtable[slot] = (uint64_t)(uintptr_t)signedPtr;
}

const OSMetaClass *hid_getMetaClass(const void *) { return gHidMeta; }

OSString *hid_newTransportString(const void *self) {
    const auto *obj = static_cast<const Nx819jHidObj *>(self);
    return OSString::withCString(obj->cfg.transport ? obj->cfg.transport : "SPI");
}
OSString *hid_newManufacturerString(const void *self) {
    const auto *obj = static_cast<const Nx819jHidObj *>(self);
    return OSString::withCString(obj->cfg.manufacturer ? obj->cfg.manufacturer : "Nubia");
}
OSString *hid_newProductString(const void *self) {
    const auto *obj = static_cast<const Nx819jHidObj *>(self);
    return OSString::withCString(obj->cfg.product ? obj->cfg.product : "NX819J HID");
}
OSNumber *hid_newVendorIDNumber(const void *self) {
    const auto *obj = static_cast<const Nx819jHidObj *>(self);
    return OSNumber::withNumber(obj->cfg.vendorId, 32);
}
OSNumber *hid_newProductIDNumber(const void *self) {
    const auto *obj = static_cast<const Nx819jHidObj *>(self);
    return OSNumber::withNumber(obj->cfg.productId, 32);
}
OSNumber *hid_newLocationIDNumber(const void *self) {
    const auto *obj = static_cast<const Nx819jHidObj *>(self);
    return OSNumber::withNumber(obj->cfg.locationId, 32);
}
OSNumber *hid_newPrimaryUsagePageNumber(const void *self) {
    const auto *obj = static_cast<const Nx819jHidObj *>(self);
    return OSNumber::withNumber(obj->cfg.primaryUsagePage, 32);
}
OSNumber *hid_newPrimaryUsageNumber(const void *self) {
    const auto *obj = static_cast<const Nx819jHidObj *>(self);
    return OSNumber::withNumber(obj->cfg.primaryUsage, 32);
}

IOReturn hid_newReportDescriptor(const void *self, IOMemoryDescriptor **descriptor) {
    if (!descriptor) return kIOReturnBadArgument;
    const auto *obj = static_cast<const Nx819jHidObj *>(self);
    if (!obj->cfg.reportDescriptor || !obj->cfg.reportDescriptorLen) {
        *descriptor = nullptr;
        return kIOReturnNotReady;
    }
    *descriptor = IOBufferMemoryDescriptor::withBytes(
        obj->cfg.reportDescriptor, obj->cfg.reportDescriptorLen, kIODirectionNone);
    return *descriptor ? kIOReturnSuccess : kIOReturnNoMemory;
}

class AdoptedHidMetaClass final : public OSMetaClass {
public:
    static void *operator new(size_t, void *p) noexcept { return p; }
    AdoptedHidMetaClass(const char *name, const OSMetaClass *superClass, unsigned int size)
        : OSMetaClass(name, superClass, size) {}
    OSObject *alloc() const override { return nullptr; }
};

alignas(AdoptedHidMetaClass) unsigned char gHidMetaStorage[sizeof(AdoptedHidMetaClass)];

const OSMetaClass *findMetaClass(const char *name) {
    const OSSymbol *sym = OSSymbol::withCString(name);
    if (!sym) return nullptr;
    const OSMetaClass *meta = OSMetaClass::getMetaClassWithName(sym);
    sym->release();
    return meta;
}

bool setStr(OSDictionary *d, const char *k, const char *v) {
    OSString *s = OSString::withCString(v);
    if (!s) return false;
    bool ok = d->setObject(k, s);
    s->release();
    return ok;
}

bool setU32(OSDictionary *d, const char *k, uint32_t v) {
    OSNumber *n = OSNumber::withNumber(v, 32);
    if (!n) return false;
    bool ok = d->setObject(k, n);
    n->release();
    return ok;
}

bool registerEventDriverMatch(uint32_t vendorId, uint32_t productId, bool digitizer) {
    if (!gIOCatalogue) return false;
    OSDictionary *d = OSDictionary::withCapacity(8);
    OSArray *arr = OSArray::withCapacity(1);
    if (!d || !arr) {
        OSSafeReleaseNULL(d);
        OSSafeReleaseNULL(arr);
        return false;
    }
    bool ok = setStr(d, "CFBundleIdentifier", "com.apple.iokit.IOHIDFamily") &&
              setStr(d, "IOClass", "IOHIDEventDriver") &&
              setStr(d, "IOProviderClass", "IOHIDInterface") &&
              setU32(d, "VendorID", vendorId) &&
              setU32(d, "ProductID", productId) &&
              setU32(d, "IOProbeScore", 3000u);
    if (ok && digitizer) {
        ok = d->setObject("DigitizerCollectionDispatch", kOSBooleanTrue) &&
             d->setObject("DisplayIntegrated", kOSBooleanTrue);
    }
    if (ok) {
        arr->setObject(d);
        ok = gIOCatalogue->addDrivers(arr, true);
    }
    d->release();
    arr->release();
    printf("[nx-hid] IOCatalogue match vid=%#x pid=%#x dig=%u -> %s\n",
           vendorId, productId, digitizer ? 1u : 0u, ok ? "OK" : "FAIL");
    return ok;
}

}  // namespace

extern "C" bool nx819j_hid_ensure_ready(void) {
    if (__atomic_load_n(&gHidReady, __ATOMIC_ACQUIRE)) {
        return true;
    }
    const OSMetaClass *baseMeta = findMetaClass("IOHIDDevice");
    if (!baseMeta) {
        (void)OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
        baseMeta = findMetaClass("IOHIDDevice");
    }
    if (!baseMeta) {
        printf("[nx-hid] IOHIDDevice metaclass missing\n");
        return false;
    }
    const unsigned int instSize = baseMeta->getClassSize();
    if (instSize != NX819J_HID_INSTANCE_SIZE) {
        printf("[nx-hid] instance size mismatch got=0x%x want=0x%x\n",
               instSize, (unsigned)NX819J_HID_INSTANCE_SIZE);
        return false;
    }
    const uintptr_t slide = (uintptr_t)baseMeta - NX819J_HID_METACLASS_VA;
    if ((slide & 0x3fffull) != 0) {
        printf("[nx-hid] unaligned slide %llx\n", (unsigned long long)slide);
        return false;
    }
    const uintptr_t liveVtableAddr = NX819J_HID_VTABLE_VA + slide;
    const uintptr_t c2Addr = NX819J_HID_C2_VA + slide;
    if (!canonicalKernelVa(liveVtableAddr) || (liveVtableAddr & 7u) != 0 ||
        !canonicalKernelVa(c2Addr) || (c2Addr & 3u) != 0) {
        printf("[nx-hid] invalid vtable=%p or c2=%p\n",
               (void *)liveVtableAddr, (void *)c2Addr);
        return false;
    }
    const volatile uint64_t *liveVtable = (const volatile uint64_t *)liveVtableAddr;
    for (unsigned s = 0; s < NX819J_HID_SLOT_COUNT; ++s) {
        const uintptr_t target = (uintptr_t)ptrauth_strip(
            (void *)(uintptr_t)liveVtable[s], ptrauth_key_function_pointer);
        if (!canonicalKernelVa(target) || (target & 3u) != 0) {
            printf("[nx-hid] live vtable slot %u invalid (%p)\n", s, (void *)target);
            return false;
        }
    }

    gLiveHidVtable = liveVtable;
    gHidC2Addr = c2Addr;
    for (unsigned s = 0; s < NX819J_HID_SLOT_COUNT; ++s) {
        const uint16_t div = nx819j_hid_slot_diversity[s];
        void *resigned = ptrauth_auth_and_resign(
            (void *)(uintptr_t)liveVtable[s],
            ptrauth_key_function_pointer,
            ptrauth_blend_discriminator((void *)(uintptr_t)&liveVtable[s], div),
            ptrauth_key_function_pointer,
            ptrauth_blend_discriminator((void *)&gAdoptedHidVtable[s], div));
        gAdoptedHidVtable[s] = (uint64_t)(uintptr_t)resigned;
    }

    installHidOverride(NX819J_HID_SLOT_GET_METACLASS, (void *)&hid_getMetaClass);
    installHidOverride(NX819J_HID_SLOT_NEW_TRANSPORT, (void *)&hid_newTransportString);
    installHidOverride(NX819J_HID_SLOT_NEW_MANUF,     (void *)&hid_newManufacturerString);
    installHidOverride(NX819J_HID_SLOT_NEW_PRODUCT,   (void *)&hid_newProductString);
    installHidOverride(NX819J_HID_SLOT_NEW_VID,       (void *)&hid_newVendorIDNumber);
    installHidOverride(NX819J_HID_SLOT_NEW_PID,       (void *)&hid_newProductIDNumber);
    installHidOverride(NX819J_HID_SLOT_NEW_LOCATION,  (void *)&hid_newLocationIDNumber);
    installHidOverride(NX819J_HID_SLOT_NEW_USAGE,     (void *)&hid_newPrimaryUsageNumber);
    installHidOverride(NX819J_HID_SLOT_NEW_USAGE_PAGE,(void *)&hid_newPrimaryUsagePageNumber);
    installHidOverride(NX819J_HID_SLOT_NEW_DESC,      (void *)&hid_newReportDescriptor);

    void *modHandle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!modHandle) {
        printf("[nx-hid] preModLoad failed\n");
        return false;
    }
    gHidMeta = new (gHidMetaStorage) AdoptedHidMetaClass(
        "Nx819jHidDevice", baseMeta, (unsigned int)sizeof(Nx819jHidObj));
    const OSReturn postRc = OSMetaClass::postModLoad(modHandle);
    if (postRc != kOSReturnSuccess) {
        printf("[nx-hid] postModLoad failed 0x%x\n", postRc);
        return false;
    }

    __atomic_store_n(&gHidReady, 1u, __ATOMIC_RELEASE);
    printf("[nx-hid] adopted IOHIDDevice (%u slots, size=0x%x, slide=%llx)\n",
           (unsigned)NX819J_HID_SLOT_COUNT, instSize, (unsigned long long)slide);
    return true;
}

extern "C" IOService *nx819j_hid_create_device(IOService *provider, const Nx819jHidConfig *cfg) {
    if (!provider || !cfg || !nx819j_hid_ensure_ready()) {
        return nullptr;
    }
    (void)registerEventDriverMatch(cfg->vendorId, cfg->productId, cfg->digitizer);

    void *mem = OSObject::operator new(sizeof(Nx819jHidObj));
    if (!mem) return nullptr;
    memset(mem, 0, sizeof(Nx819jHidObj));

    auto *obj = static_cast<Nx819jHidObj *>(mem);
    obj->cfg = *cfg;

    typedef void (*C2Fn)(void *, const OSMetaClass *);
    C2Fn c2 = reinterpret_cast<C2Fn>(
        ptrauth_sign_unauthenticated((void *)gHidC2Addr, ptrauth_key_function_pointer, 0));
    c2(mem, gHidMeta);

    void *signedVptr = ptrauth_sign_unauthenticated(
        (void *)gAdoptedHidVtable,
        ptrauth_key_cxx_vtable_pointer,
        ptrauth_blend_discriminator(mem, kMetaClassBaseDiversity));
    memcpy(mem, &signedVptr, sizeof(signedVptr));

    IOService *svc = reinterpret_cast<IOService *>(mem);
    if (!svc->init() || !svc->attach(provider) || !svc->start(provider)) {
        printf("[nx-hid] init/attach/start failed for %s\n", cfg->product ? cfg->product : "HID");
        svc->detach(provider);
        svc->release();
        return nullptr;
    }
    svc->registerService();
    printf("[nx-hid] published %s (vid=%#x pid=%#x)\n",
           cfg->product ? cfg->product : "HID", cfg->vendorId, cfg->productId);
    return svc;
}

extern "C" IOReturn nx819j_hid_handle_report(IOService *dev, IOMemoryDescriptor *report,
                                             uint32_t reportType, IOOptionBits options) {
    if (!dev || !report || !__atomic_load_n(&gHidReady, __ATOMIC_ACQUIRE)) {
        return kIOReturnNotReady;
    }
    typedef IOReturn (*HandleReportFn)(void *, IOMemoryDescriptor *, uint32_t, IOOptionBits);
    return hidSlot<HandleReportFn>(NX819J_HID_SLOT_HANDLE_REPORT)(dev, report, reportType, options);
}
