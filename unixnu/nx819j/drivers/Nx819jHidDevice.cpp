// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 XingChenRS <https://github.com/XingChenRS>
// NX819J (SM8975) runtime-adopted IOHIDDevice for iPhone17,2 (iOS 27 24A446, arm64e).
// Zero IOHIDFamily link symbols: adopts live prelinked com.apple.iokit.IOHIDFamily metaclass & vtable
// using build-time extracted 24A446 slot PAC diversities (Nx819jHidSlots.h).
// R17 fixes (verified against kernel.macho, PaganiInput.cpp, and ShengNativeHidInput.cpp):
//   - Sets HIDDefaultBehavior=true & Built-In=true BEFORE IOHIDDevice::start() (required by backboardd!)
//   - For digitizer: sets DisplayIntegrated=true & DigitizerCollectionDispatch=true, registers scoped XML
//     IOHIDEventDriver personality, and installs the verified 24A446 220-slot arm64e edge-swipe hook
//     (kIOHIDDigitizerEventFromEdgeTip = 0x800) for bottom-edge Lock Screen swipe-up unlock.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSUnserialize.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <ptrauth.h>
#include <stdint.h>
#include <string.h>

#include "Nx819jHidDevice.h"
#include "Nx819jHidSlots.h"

extern kmod_info_t g_kernel_kmod_info;
extern "C" void nx819j_ramoops_tail_puts(const char *s);

namespace {

constexpr uint16_t kMetaClassBaseDiversity = 0xcda1;

void hidLog(const char *msg) {
    printf("%s", msg);
    nx819j_ramoops_tail_puts(msg);
}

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

// Scoped IOHIDEventDriver personality for the SPI touchscreen (matching PaganiHidEvents.h:21-44).
bool registerTouchEventDriverPersonality(const char *product) {
    if (!gIOCatalogue || !product) return false;
    char xml[1024];
    int n = snprintf(
        xml, sizeof(xml),
        "<array><dict>"
        "<key>IOClass</key><string>IOHIDEventDriver</string>"
        "<key>IOProviderClass</key><string>IOHIDInterface</string>"
        "<key>CFBundleIdentifier</key><string>com.apple.iokit.IOHIDFamily</string>"
        "<key>HIDDefaultBehavior</key><string></string>"
        "<key>Transport</key><string>SPI</string>"
        "<key>IOPropertyMatch</key><dict>"
        "<key>Product</key><string>%s</string></dict>"
        "<key>DeviceUsagePairs</key><array><dict>"
        "<key>DeviceUsagePage</key><integer>13</integer>"
        "<key>DeviceUsage</key><integer>4</integer></dict></array>"
        "<key>PrimaryUsagePage</key><integer>13</integer>"
        "<key>PrimaryUsage</key><integer>4</integer>"
        "<key>Built-In</key><true/>"
        "<key>DisplayIntegrated</key><true/>"
        "<key>DigitizerCollectionDispatch</key><true/>"
        "</dict></array>",
        product);
    if (n <= 0 || (size_t)n >= sizeof(xml)) return false;
    OSObject *obj = OSUnserializeXML(xml);
    OSArray *arr = OSDynamicCast(OSArray, obj);
    bool ok = arr && gIOCatalogue->addDrivers(arr, false);
    OSSafeReleaseNULL(obj);
    char msg[160];
    snprintf(msg, sizeof(msg), "[nx-hid] touch personality (%s) -> %s\n", product, ok ? "OK" : "FAIL");
    hidLog(msg);
    return ok;
}

// Scoped IOHIDEventDriver personality for SPMI built-in side buttons (Power/Vol+/Vol-/Ring).
// Required because iOS 27 stock IOHIDEventDriver Info.plist does not auto-match Transport="SPMI".
bool registerButtonsEventDriverPersonality(const char *product) {
    if (!gIOCatalogue || !product) return false;
    char xml[1024];
    int n = snprintf(
        xml, sizeof(xml),
        "<array><dict>"
        "<key>IOClass</key><string>IOHIDEventDriver</string>"
        "<key>IOProviderClass</key><string>IOHIDInterface</string>"
        "<key>CFBundleIdentifier</key><string>com.apple.iokit.IOHIDFamily</string>"
        "<key>HIDDefaultBehavior</key><string></string>"
        "<key>Transport</key><string>SPMI</string>"
        "<key>IOPropertyMatch</key><dict>"
        "<key>Product</key><string>%s</string></dict>"
        "<key>PrimaryUsagePage</key><integer>1</integer>"
        "<key>PrimaryUsage</key><integer>6</integer>"
        "<key>Built-In</key><true/>"
        "</dict></array>",
        product);
    if (n <= 0 || (size_t)n >= sizeof(xml)) return false;
    OSObject *obj = OSUnserializeXML(xml);
    OSArray *arr = OSDynamicCast(OSArray, obj);
    bool ok = arr && gIOCatalogue->addDrivers(arr, false);
    OSSafeReleaseNULL(obj);
    char msg[160];
    snprintf(msg, sizeof(msg), "[nx-hid] buttons personality (%s) -> %s\n", product, ok ? "OK" : "FAIL");
    hidLog(msg);
    return ok;
}

// --- Verified iOS 27 (24A446, IOHIDFamily-2238.120.5) arm64e edge-swipe hook ---
// Marks contacts originating within 48 px of a panel edge with kIOHIDDigitizerEventFromEdgeTip (0x800)
// through movement and lift so iPhone17,2 Lock Screen home-bar swipe-up and Control Center work.
// All 220 slot PAC diversities verified 0/220 mismatches against release/unixnu-r16 kernel.macho.
namespace edge {
enum : unsigned {
    kDispatch = 198,
    kGetType = 18,
    kGetInteger = 23,
    kSetInteger = 24,
    kGetFixed = 25,
    kContacts = 256,
};
enum : uint32_t {
    kDigitizer = 11,
    kX = 0xB0000,
    kY = 0xB0001,
    kIndex = 0xB0005,
    kMask = 0xB0007,
    kTouch = 0xB0009,
    kMaskTouch = 2,
    kFromEdgeTip = 0x800,
};
enum : uint16_t {
    kDivDispatch = 0x1134,
    kDivGetType = 0x8758,
    kDivGetInteger = 0x02c5,
    kDivSetInteger = 0x130e,
    kDivGetFixed = 0xf637,
};

static const uint16_t kSlotDiversity[] = {
    0x3771,0x56b7,0xbaa2,0x3607,0x2e4a,0x3a87,0x89a9,0xfffc,0xfc74,0x5635,0xbe60,0x32e5,
    0x9209,0x4a6a,0xedc5,0x5c68,0x6a10,0x7a2a,0xaf75,0x137e,0x0655,0x43aa,0x12e9,0x4578,
    0x4275,0xff53,0x1814,0x122e,0x13f6,0x1d35,0xacb1,0x7eb0,0x1262,0x82eb,0x164e,0x37a5,
    0xb659,0x6c51,0xa20f,0xb3b6,0x6bcb,0x5a20,0x5062,0x00d7,0x7c85,0x8a26,0x3539,0x688b,
    0x1e60,0x1955,0x0689,0xc256,0xa383,0xf021,0x1f0a,0xb4bb,0x8ffc,0xb5b9,0x8764,0x5d96,
    0x80d9,0x0c9c,0x5d0a,0xcbcc,0x617d,0x848a,0x2312,0x3540,0xc257,0x3025,0x9fc2,0x5038,
    0xc666,0x6cc3,0x550c,0xa19a,0xa51b,0x4577,0x573c,0x1a4e,0x6c3d,0xb049,0xc4b2,0xc90d,
    0x7d59,0x4897,0x3c68,0xb085,0x4529,0x639f,0xccfb,0x55eb,0xe933,0xaec3,0x5ec5,0x5219,
    0xc6b2,0x8a43,0x4a20,0xd9f2,0x981a,0xa27f,0xc4f9,0x6b87,0x60a1,0x7e78,0x36aa,0x86ef,
    0x9be9,0x7318,0x93b7,0x638e,0x61a6,0x9175,0x136b,0xdb58,0x4a31,0x0988,0x5393,0xabe0,
    0x0ad9,0x6c99,0xd52d,0xe213,0x308f,0xd78d,0x3a1d,0xa390,0x240b,0x1b89,0x8d3c,0x2652,
    0x7f14,0x0759,0x63c4,0x800f,0x9cc2,0x02ac,0x785f,0xcc6b,0x82cd,0x808e,0x37ce,0xa4c7,
    0xe8de,0xa343,0x4bc0,0xf8a6,0xac7f,0x7974,0xea1b,0x4b35,0x9eb4,0x595a,0x5b2b,0x699e,
    0x2b52,0xf40e,0x0ddb,0x0f88,0x8700,0x36c3,0x058e,0xf16e,0x3a71,0xda1e,0x10b6,0x8654,
    0x96c3,0x4cb5,0x19b8,0x6518,0x5717,0xd2bf,0x09fa,0xad91,0xd335,0x4902,0xae57,0xaad9,
    0x5299,0xe604,0x8660,0x0189,0xc3de,0x41f6,0x5c1e,0xb54e,0xef25,0x4bdd,0xefa8,0x9835,
    0xae71,0x67cf,0xa85e,0x7b4f,0x4abb,0xc0d0,0x1134,0x7eca,0xf128,0xc748,0xa49a,0xde1d,
    0x90ba,0xea29,0xce88,0xc62d,0x0078,0x0dce,0x454b,0xc58b,0xe23b,0x2684,0xcca1,0xfe11,
    0x69fc,0xaaca,0x6518,0x7547,
};
static constexpr unsigned kDriverSlots = sizeof(kSlotDiversity) / sizeof(kSlotDiversity[0]);

alignas(16) void *gWrappedVtable[kDriverSlots];
void (*gOriginalDispatch)(IOService *, OSObject *, IOOptionBits) = nullptr;
bool gFromEdge[kContacts];
int32_t gEdgeX = 48 * 65536 / 1216;
int32_t gEdgeY = 48 * 65536 / 2688;

void **vtableOf(void *object) {
    return reinterpret_cast<void **>(ptrauth_auth_data(
        *reinterpret_cast<void **>(object),
        ptrauth_key_process_independent_data,
        ptrauth_blend_discriminator(object, kMetaClassBaseDiversity)));
}

template <typename R, typename... A>
R call(void *object, unsigned slot, uint16_t diversity, A... args) {
    void **entry = vtableOf(object) + slot;
    void *fn = ptrauth_auth_and_resign(
        *entry,
        ptrauth_key_function_pointer,
        ptrauth_blend_discriminator(entry, diversity),
        ptrauth_key_function_pointer,
        0);
    return reinterpret_cast<R (*)(void *, A...)>(fn)(object, args...);
}

bool mark(void *child) {
    if (call<uint32_t, IOOptionBits>(child, kGetType, kDivGetType, 0) != kDigitizer) return false;
    const uint32_t index = (uint32_t)call<int32_t, uint32_t, IOOptionBits>(child, kGetInteger, kDivGetInteger, kIndex, 0);
    if (index >= kContacts) return false;
    const uint32_t mask = (uint32_t)call<int32_t, uint32_t, IOOptionBits>(child, kGetInteger, kDivGetInteger, kMask, 0);
    const bool touch = call<int32_t, uint32_t, IOOptionBits>(child, kGetInteger, kDivGetInteger, kTouch, 0) != 0;
    if ((mask & kMaskTouch) && touch) {
        const int32_t x = call<int32_t, uint32_t, IOOptionBits>(child, kGetFixed, kDivGetFixed, kX, 0);
        const int32_t y = call<int32_t, uint32_t, IOOptionBits>(child, kGetFixed, kDivGetFixed, kY, 0);
        gFromEdge[index] = (x < gEdgeX || x > 65536 - gEdgeX || y < gEdgeY || y > 65536 - gEdgeY);
    }
    const bool edged = gFromEdge[index];
    if (edged) {
        call<void, uint32_t, int32_t, IOOptionBits>(child, kSetInteger, kDivSetInteger, kMask, (int32_t)(mask | kFromEdgeTip), 0);
    }
    if (!touch && (mask & kMaskTouch)) gFromEdge[index] = false;
    return edged;
}

void dispatch(IOService *self, OSObject *event, IOOptionBits options) {
    if (event && call<uint32_t, IOOptionBits>(event, kGetType, kDivGetType, 0) == kDigitizer) {
        OSArray *children = *reinterpret_cast<OSArray **>(reinterpret_cast<uint8_t *>(event) + 24);
        if (children && OSDynamicCast(OSArray, children) && children->getCount()) {
            bool any = false;
            for (unsigned i = 0; i < children->getCount(); ++i) {
                OSObject *child = children->getObject(i);
                if (child && child->metaCast("IOHIDEvent")) any |= mark(child);
            }
            if (any) {
                const uint32_t mask = (uint32_t)call<int32_t, uint32_t, IOOptionBits>(event, kGetInteger, kDivGetInteger, kMask, 0);
                call<void, uint32_t, int32_t, IOOptionBits>(event, kSetInteger, kDivSetInteger, kMask, (int32_t)(mask | kFromEdgeTip), 0);
            }
        } else if (!children) {
            mark(event);
        }
    }
    gOriginalDispatch(self, event, options);
}

bool install(IORegistryEntry *driver) {
    if (gOriginalDispatch) return true;
    if (!driver) return false;
    const OSMetaClass *meta = driver->getMetaClass();
    const char *name = meta ? meta->getClassName() : nullptr;
    if (!name || (strcmp(name, "IOHIDEventDriver") != 0 && strcmp(name, "AppleUserHIDEventService") != 0)) {
        return false;
    }
    PE_Video video = {};
    if (PE_current_console(&video) == 0 && video.v_width > 96 && video.v_height > 96) {
        gEdgeX = (int32_t)(48u * 65536u / (uint32_t)video.v_width);
        gEdgeY = (int32_t)(48u * 65536u / (uint32_t)video.v_height);
    }
    void **table = vtableOf(driver);
    void (*orig)(IOService *, OSObject *, IOOptionBits) = nullptr;
    for (unsigned i = 0; i < kDriverSlots; ++i) {
        void *entry = table[i];
        void *fn = entry ? ptrauth_strip(entry, ptrauth_key_function_pointer) : nullptr;
        if (!entry || ptrauth_sign_unauthenticated(
                          fn, ptrauth_key_function_pointer,
                          ptrauth_blend_discriminator(&table[i], kSlotDiversity[i])) != entry) {
            char msg[128];
            snprintf(msg, sizeof(msg), "[nx-hid] edge hook mismatch at slot %u (%s)\n", i, name);
            hidLog(msg);
            return false;
        }
        if (i == kDispatch) {
            orig = reinterpret_cast<void (*)(IOService *, OSObject *, IOOptionBits)>(
                ptrauth_sign_unauthenticated(fn, ptrauth_key_function_pointer, 0));
            fn = ptrauth_strip(reinterpret_cast<void *>(&dispatch), ptrauth_key_function_pointer);
        }
        gWrappedVtable[i] = ptrauth_sign_unauthenticated(
            fn, ptrauth_key_function_pointer,
            ptrauth_blend_discriminator(&gWrappedVtable[i], kSlotDiversity[i]));
    }
    if (!orig) return false;
    gOriginalDispatch = orig;
    __asm__ volatile("dmb ish" ::: "memory");
    *reinterpret_cast<void **>(driver) = ptrauth_sign_unauthenticated(
        static_cast<void *>(gWrappedVtable), ptrauth_key_process_independent_data,
        ptrauth_blend_discriminator(driver, kMetaClassBaseDiversity));
    char msg[160];
    snprintf(msg, sizeof(msg), "[nx-hid] edge hook installed on %s (edgeX=%d edgeY=%d)\n", name, gEdgeX, gEdgeY);
    hidLog(msg);
    return true;
}
}  // namespace edge

IORegistryEntry *findEventDriver(IORegistryEntry *parent, unsigned depth) {
    if (!parent || !depth) return nullptr;
    OSIterator *it = parent->getChildIterator(gIOServicePlane);
    if (!it) return nullptr;
    IORegistryEntry *found = nullptr;
    while (OSObject *child = it->getNextObject()) {
        IORegistryEntry *entry = OSDynamicCast(IORegistryEntry, child);
        if (!entry) continue;
        if (entry->metaCast("IOHIDEventDriver")) {
            found = entry;
            found->retain();
            break;
        }
        found = findEventDriver(entry, depth - 1u);
        if (found) break;
    }
    it->release();
    return found;
}

uint32_t getU32Prop(IORegistryEntry *entry, const char *key) {
    OSNumber *n = OSDynamicCast(OSNumber, entry->getProperty(key));
    return n ? n->unsigned32BitValue() : 0xffffu;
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
        hidLog("[nx-hid] IOHIDDevice metaclass missing\n");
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
        hidLog("[nx-hid] preModLoad failed\n");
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
    if (cfg->digitizer) {
        (void)registerTouchEventDriverPersonality(cfg->product ? cfg->product : "NX819J Touch Screen");
    } else {
        (void)registerButtonsEventDriverPersonality(cfg->product ? cfg->product : "NX819J Hardware Buttons");
    }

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
    if (!svc->init() || !svc->attach(provider)) {
        printf("[nx-hid] init/attach failed for %s\n", cfg->product ? cfg->product : "HID");
        svc->detach(provider);
        svc->release();
        return nullptr;
    }

    // MANDATORY before IOHIDDevice::start(): backboardd & IOHIDEventDriver read these during start()!
    svc->setProperty("HIDDefaultBehavior", kOSBooleanTrue);
    svc->setProperty("Built-In", kOSBooleanTrue);
    if (cfg->digitizer) {
        svc->setProperty("DisplayIntegrated", kOSBooleanTrue);
        svc->setProperty("DigitizerCollectionDispatch", kOSBooleanTrue);
    }

    if (!svc->start(provider)) {
        printf("[nx-hid] start failed for %s\n", cfg->product ? cfg->product : "HID");
        svc->detach(provider);
        svc->release();
        return nullptr;
    }
    svc->registerService();
    char msg[192];
    snprintf(msg, sizeof(msg), "[nx-hid] published %s (vid=%#x pid=%#x dig=%u Built-In=1)\n",
             cfg->product ? cfg->product : "HID", cfg->vendorId, cfg->productId, cfg->digitizer ? 1u : 0u);
    hidLog(msg);
    return svc;
}

extern "C" bool nx819j_hid_bind_event_driver(IOService *dev, bool installTouchEdge) {
    if (!dev) return false;
    IORegistryEntry *drv = findEventDriver(dev, 4u);
    if (!drv) return false;
    const OSMetaClass *mc = drv->getMetaClass();
    const char *cname = mc ? mc->getClassName() : "?";
    const bool builtIn = (drv->getProperty("Built-In") == kOSBooleanTrue);
    const bool dispInt = (drv->getProperty("DisplayIntegrated") == kOSBooleanTrue);
    const uint32_t up = getU32Prop(drv, "PrimaryUsagePage");
    const uint32_t u = getU32Prop(drv, "PrimaryUsage");
    bool edgeOk = true;
    if (installTouchEdge) {
        edgeOk = edge::install(drv);
    }
    char msg[192];
    snprintf(msg, sizeof(msg), "[nx-hid] bound %s (dig=%u bi=%u di=%u usage=%#x/%#x edge=%u)\n",
             cname, installTouchEdge ? 1u : 0u, builtIn ? 1u : 0u, dispInt ? 1u : 0u, up, u, edgeOk ? 1u : 0u);
    hidLog(msg);
    drv->release();
    return true;
}

extern "C" IOReturn nx819j_hid_handle_report(IOService *dev, IOMemoryDescriptor *report,
                                             uint32_t reportType, IOOptionBits options) {
    if (!dev || !report || !__atomic_load_n(&gHidReady, __ATOMIC_ACQUIRE)) {
        return kIOReturnNotReady;
    }
    typedef IOReturn (*HandleReportFn)(void *, IOMemoryDescriptor *, uint32_t, IOOptionBits);
    return hidSlot<HandleReportFn>(NX819J_HID_SLOT_HANDLE_REPORT)(dev, report, reportType, options);
}
