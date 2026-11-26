#ifndef RAVYN_APFS_OBJECT_DISPATCH_H
#define RAVYN_APFS_OBJECT_DISPATCH_H
#include <libkern/c++/OSObject.h>
#include <libkern/c++/OSMetaClass.h>
#if defined(RAVYN_LEGACY_IOKIT_PAC_BRIDGE) || defined(RAVYN_APFS_CALLBACK_BRIDGE)
#include <kern/debug.h>
#endif
extern "C" unsigned char rvn_apfs_const_begin[], rvn_apfs_const_end[];
extern "C" unsigned char rvn_apfs_ztv_begin[], rvn_apfs_ztv_end[];
#ifdef RAVYN_ES_PROVIDER
extern "C" unsigned char rvn_es_const_begin[], rvn_es_const_end[];
extern "C" unsigned char rvn_es_ztv_begin[], rvn_es_ztv_end[];
#endif

static const uintptr_t *
apfsIOKitSlot(const OSMetaClassBase *entry, uintptr_t offset)
{
    const uintptr_t table = *reinterpret_cast<const uintptr_t *>(entry);
    uintptr_t begin = reinterpret_cast<uintptr_t>(rvn_apfs_const_begin);
    uintptr_t end = reinterpret_cast<uintptr_t>(rvn_apfs_const_end);
    const uintptr_t zBegin = reinterpret_cast<uintptr_t>(rvn_apfs_ztv_begin);
    const uintptr_t zEnd = reinterpret_cast<uintptr_t>(rvn_apfs_ztv_end);
    if (table >= zBegin && table < zEnd) { begin = zBegin; end = zEnd; }
#ifdef RAVYN_ES_PROVIDER
    const uintptr_t esBegin = reinterpret_cast<uintptr_t>(rvn_es_const_begin);
    const uintptr_t esEnd = reinterpret_cast<uintptr_t>(rvn_es_const_end);
    const uintptr_t esZBegin = reinterpret_cast<uintptr_t>(rvn_es_ztv_begin);
    const uintptr_t esZEnd = reinterpret_cast<uintptr_t>(rvn_es_ztv_end);
    if (table >= esZBegin && table < esZEnd) { begin = esZBegin; end = esZEnd; }
    if (table >= esBegin && table < esEnd) {
        begin = esBegin;
        end = esEnd;
    }
#endif
    if (table < begin || table >= end || end - table < offset + sizeof(uintptr_t)) {
        return nullptr;
    }

    return reinterpret_cast<const uintptr_t *>(table + offset);
}

template <typename Method>
static Method
apfsIOKitMethod(const OSMetaClassBase *entry, uintptr_t offset)
{
    const auto *slot = apfsIOKitSlot(entry, offset);
    if (!slot) return nullptr;

    // Host C++ calls use the ARM64 ABI. Leave the original arm64e entry
    // intact for calls made by the APFS provider itself.
    uintptr_t target = *slot;
    __asm__ volatile(".arch_extension pauth\n\txpaci %0" : "+r"(target));
    return reinterpret_cast<Method>(target);
}

#if defined(RAVYN_LEGACY_IOKIT_PAC_BRIDGE) || defined(RAVYN_APFS_CALLBACK_BRIDGE)
template <typename Method>
static Method
apfsAuthenticatedIOKitMethod(const OSMetaClassBase *entry, uintptr_t offset, uint16_t diversity)
{
    const auto *slot = apfsIOKitSlot(entry, offset);
    if (!slot) return nullptr;

    // The audited Big Sur slots use key IA with address diversity.
    const uintptr_t modifier = (reinterpret_cast<uintptr_t>(slot) & 0x0000ffffffffffffULL)
        | (static_cast<uintptr_t>(diversity) << 48);
    uintptr_t target = *slot;
    if (!target) panic("Missing Big Sur IOKit method at offset %lx", offset);
    uintptr_t raw = target;
    __asm__ volatile(".arch_extension pauth\n\tautia %0, %2\n\txpaci %1"
        : "+&r"(target), "+&r"(raw) : "r"(modifier));
    if (target != raw) panic("Big Sur IOKit method authentication failed at offset %lx", offset);
    return reinterpret_cast<Method>(target);
}

using APFSObjectFree = void (*)(OSObject *);

static APFSObjectFree
apfsObjectFreeMethod(const OSObject *object)
{
    const uintptr_t table = *reinterpret_cast<const uintptr_t *>(object);
    const auto inSyntheticTables = [table](const unsigned char *begin, const unsigned char *end) {
        return table >= reinterpret_cast<uintptr_t>(begin) && table < reinterpret_cast<uintptr_t>(end);
    };
    // Synthetic base tables have a raw host free() alias at 0x70.
    // Their donor free() slot may contain a host capacity or string method.
    if (inSyntheticTables(rvn_apfs_ztv_begin, rvn_apfs_ztv_end)
#ifdef RAVYN_ES_PROVIDER
        || inSyntheticTables(rvn_es_ztv_begin, rvn_es_ztv_end)
#endif
    ) {
        return apfsIOKitMethod<APFSObjectFree>(object, 0x70);
    }
    return apfsAuthenticatedIOKitMethod<APFSObjectFree>(object, 0xb0, 0xedc5);
}
#endif

// Shared retain/release slots precede version-specific vtable padding.
// Preserve donor overrides while crossing into the host ARM64 call ABI.
static void apfsTaggedRetain(const OSMetaClassBase *entry, const void *tag)
{
    auto method = apfsIOKitMethod<void (*)(const OSMetaClassBase *, const void *)>(entry, 0x48);
    if (method) method(entry, tag); else entry->taggedRetain(tag);
}
static void apfsTaggedRelease(const OSMetaClassBase *entry, const void *tag)
{
    auto method = apfsIOKitMethod<void (*)(const OSMetaClassBase *, const void *)>(entry, 0x50);
    if (method) method(entry, tag); else entry->taggedRelease(tag);
}
#ifdef RAVYN_LEGACY_IOKIT_PAC_BRIDGE
static bool apfsObjectIsEqual(const OSMetaClassBase *entry, const OSMetaClassBase *other)
{
    using Method = bool (*)(const OSMetaClassBase *, const OSMetaClassBase *);
    auto method = apfsAuthenticatedIOKitMethod<Method>(entry, 0x40, 0xfc74);
    return method ? method(entry, other) : entry->isEqualTo(other);
}
#endif

static bool apfsObjectSerialize(const OSMetaClassBase *entry, OSSerialize *serializer)
{
    using Method = bool (*)(const OSMetaClassBase *, OSSerialize *);
#ifdef RAVYN_LEGACY_IOKIT_PAC_BRIDGE
    auto method = apfsAuthenticatedIOKitMethod<Method>(entry, 0x30, 0x89a9);
#else
    auto method = apfsIOKitMethod<Method>(entry, 0x30);
#endif
    return method ? method(entry, serializer) : entry->serialize(serializer);
}
static const OSMetaClass *apfsObjectMetaClass(const OSMetaClassBase *entry)
{
    auto method = apfsIOKitMethod<const OSMetaClass *(*)(const OSMetaClassBase *)>(entry, 0x38);
    return method ? method(entry) : entry->getMetaClass();
}
static OSObject *apfsMetaAlloc(const OSMetaClass *entry)
{
    auto method = apfsIOKitMethod<OSObject *(*)(const OSMetaClass *)>(entry, 0x68);
    return method ? method(entry) : entry->alloc();
}

extern "C" const OSMetaClass *apfsCopyMetaClass(const OSSymbol *) __asm("__ZN11OSMetaClass21copyMetaClassWithNameEPK8OSSymbol");
extern "C" void apfsReleaseMetaClass(const OSMetaClass *) __asm("__ZNK11OSMetaClass16releaseMetaClassEv");
static OSObject *apfsAllocClassWithName(const OSSymbol *name)
{
    const OSMetaClass *meta = apfsCopyMetaClass(name);
    if (!meta) return nullptr;
    OSObject *result = apfsMetaAlloc(meta);
    apfsReleaseMetaClass(meta);
    return result;
}


static void apfsObjectRetain(const OSMetaClassBase *entry)
{
    using Method = void (*)(const OSMetaClassBase *);
#if defined(RAVYN_LEGACY_IOKIT_PAC_BRIDGE) || defined(RAVYN_APFS_CALLBACK_BRIDGE)
    auto method = apfsAuthenticatedIOKitMethod<Method>(entry, 0x20, 0x2e4a);
#else
    auto method = apfsIOKitMethod<Method>(entry, 0x20);
#endif
    if (method) method(entry); else entry->retain();
}
static void apfsObjectRelease(const OSMetaClassBase *entry)
{
    using Method = void (*)(const OSMetaClassBase *);
#if defined(RAVYN_LEGACY_IOKIT_PAC_BRIDGE) || defined(RAVYN_APFS_CALLBACK_BRIDGE)
    auto method = apfsAuthenticatedIOKitMethod<Method>(entry, 0x28, 0x3a87);
#else
    auto method = apfsIOKitMethod<Method>(entry, 0x28);
#endif
    if (method) method(entry); else entry->release();
}
#ifdef RAVYN_LEGACY_IOKIT_PAC_BRIDGE
#undef OSSafeReleaseNULL
#define OSSafeReleaseNULL(object) do { if (object) { apfsObjectRelease(object); (object) = NULL; } } while (0)
#undef OSSafeRelease
#define OSSafeRelease(object) do { if (object) apfsObjectRelease(object); } while (0)
#endif
#endif
