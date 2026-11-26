#include <IOKit/IOLib.h>

// The Big Sur APFS classes use padded IOKit vtables. The ravynOS ARM
// kernel uses the embedded layout, so inherited registry helpers must
// call the donor slots when their receiver is an APFS registry entry.
#include "apfs-object-dispatch.h"

template <typename Key>
using RegistryPropertyMethod = OSObject *(*)(const IORegistryEntry *, const Key *);

template <typename Key>
static OSObject *
registryGetProperty(const IORegistryEntry *entry, const Key *key, uintptr_t slot)
{
    auto method = apfsIOKitMethod<RegistryPropertyMethod<Key>>(entry, slot);
    return method ? method(entry, key) : entry->getProperty(key);
}

template <typename Key>
static OSObject *
registryCopyProperty(const IORegistryEntry *entry, const Key *key, uintptr_t slot)
{
    auto method = apfsIOKitMethod<RegistryPropertyMethod<Key>>(entry, slot);
    return method ? method(entry, key) : entry->copyProperty(key);
}

static IORegistryEntry *apfsCopyParentEntry(const IORegistryEntry *entry, const IORegistryPlane *plane)
{
    auto method = apfsIOKitMethod<IORegistryEntry *(*)(const IORegistryEntry *, const IORegistryPlane *)>(entry, 0x90);
    return method ? method(entry, plane) : entry->copyParentEntry(plane);
}

static IORegistryEntry *apfsGetParentEntry(const IORegistryEntry *entry, const IORegistryPlane *plane)
{
    auto method = apfsIOKitMethod<IORegistryEntry *(*)(const IORegistryEntry *, const IORegistryPlane *)>(entry, 0x178);
    return method ? method(entry, plane) : entry->getParentEntry(plane);
}

static IOOptionBits
apfsGetState(const IOService *service)
{
    auto method = apfsIOKitMethod<IOOptionBits (*)(const IOService *)>(service, 0x5d8);
    return method ? method(service) : service->getState();
}

static uint32_t
apfsGetBusyState(IOService *service)
{
    auto method = apfsIOKitMethod<uint32_t (*)(IOService *)>(service, 0x658);
    return method ? method(service) : service->getBusyState();
}

static bool
apfsSerializeProperties(const IORegistryEntry *entry, OSSerialize *serializer)
{
    auto method = apfsIOKitMethod<bool (*)(const IORegistryEntry *, OSSerialize *)>(entry, 0x318);
    return method ? method(entry, serializer) : entry->serializeProperties(serializer);
}

static bool
apfsAttach(IOService *service, IOService *provider)
{
    auto method = apfsIOKitMethod<bool (*)(IOService *, IOService *)>(service, 0x6a0);
    if (method) IOLog("RAVYN_APFS: IOKit attach\n");
    return method ? method(service, provider) : service->attach(provider);
}

static void
apfsDetach(IOService *service, IOService *provider)
{
    auto method = apfsIOKitMethod<void (*)(IOService *, IOService *)>(service, 0x6a8);
    if (method) IOLog("RAVYN_APFS: IOKit detach\n");
    if (method) {
        method(service, provider);
    } else {
        service->detach(provider);
    }
}

static IOService *
apfsProbe(IOService *service, IOService *provider, SInt32 *score)
{
    auto method = apfsIOKitMethod<IOService *(*)(IOService *, IOService *, SInt32 *)>(service, 0x5e8);
    if (!method) {
        return service->probe(provider, score);
    }
    IOLog("RAVYN_APFS: IOKit probe %s\n", apfsObjectMetaClass(service)->getClassName());
    auto result = method(service, provider, score);
    IOLog("RAVYN_APFS: IOKit probe accepted=%d\n", result != nullptr);
    return result;
}

static bool
apfsInit(IOService *service, OSDictionary *properties)
{
    auto method = apfsIOKitMethod<bool (*)(IOService *, OSDictionary *)>(service, 0xa8);
    return method ? method(service, properties) : service->init(properties);
}

static bool
apfsStart(IOService *service, IOService *provider)
{
    auto method = apfsIOKitMethod<bool (*)(IOService *, IOService *)>(service, 0x5f0);
    if (method) IOLog("RAVYN_APFS: IOKit start %s\n", apfsObjectMetaClass(service)->getClassName());
    return method ? method(service, provider) : service->start(provider);
}

static void
apfsStop(IOService *service, IOService *provider)
{
    auto method = apfsIOKitMethod<void (*)(IOService *, IOService *)>(service, 0x5f8);
    if (method) {
        method(service, provider);
    } else {
        service->stop(provider);
    }
}

static bool
apfsFinalize(IOService *service, IOOptionBits options)
{
    auto method = apfsIOKitMethod<bool (*)(IOService *, IOOptionBits)>(service, 0x638);
    return method ? method(service, options) : service->finalize(options);
}

static bool
apfsRequestTerminate(IOService *service, IOService *provider, IOOptionBits options)
{
    auto method = apfsIOKitMethod<bool (*)(IOService *, IOService *, IOOptionBits)>(service, 0x418);
    return method ? method(service, provider, options) : service->requestTerminate(provider, options);
}

static bool
apfsWillTerminate(IOService *service, IOService *provider, IOOptionBits options)
{
    auto method = apfsIOKitMethod<bool (*)(IOService *, IOService *, IOOptionBits)>(service, 0x420);
    return method ? method(service, provider, options) : service->willTerminate(provider, options);
}

static bool
apfsDidTerminate(IOService *service, IOService *provider, IOOptionBits options, bool *defer)
{
    auto method = apfsIOKitMethod<bool (*)(IOService *, IOService *, IOOptionBits, bool *)>(service, 0x428);
    return method ? method(service, provider, options, defer) : service->didTerminate(provider, options, defer);
}

static bool
apfsIsChild(const IORegistryEntry *entry, IORegistryEntry *child, const IORegistryPlane *plane, bool onlyChild = false)
{
    auto method = apfsIOKitMethod<bool (*)(const IORegistryEntry *, IORegistryEntry *, const IORegistryPlane *, bool)>(entry, 0x358);
    return method ? method(entry, child, plane, onlyChild) : entry->isChild(child, plane, onlyChild);
}

class IOWorkLoop;

static IOWorkLoop *
apfsGetWorkLoop(const IOService *service)
{
    auto method = apfsIOKitMethod<IOWorkLoop *(*)(const IOService *)>(service, 0x6b8);
    return method ? method(service) : service->getWorkLoop();
}

static IOService *
apfsGetClient(const IOService *service)
{
    auto method = apfsIOKitMethod<IOService *(*)(const IOService *)>(service, 0x6d0);
    return method ? method(service) : service->getClient();
}

static OSIterator *
apfsGetProviderIterator(const IOService *service)
{
    auto method = apfsIOKitMethod<OSIterator *(*)(const IOService *)>(service, 0x6c0);
    return method ? method(service) : service->getProviderIterator();
}

static bool
apfsIsOpen(const IOService *service, const IOService *forClient)
{
    auto method = apfsIOKitMethod<bool (*)(const IOService *, const IOService *)>(service, 0x610);
    return method ? method(service, forClient) : service->isOpen(forClient);
}

static void
apfsClose(IOService *service, IOService *forClient, IOOptionBits options = 0)
{
    auto method = apfsIOKitMethod<void (*)(IOService *, IOService *, IOOptionBits)>(service, 0x608);
    if (method) {
        method(service, forClient, options);
    } else {
        service->close(forClient, options);
    }
}

static bool
apfsTerminateClient(IOService *service, IOService *client, IOOptionBits options)
{
    auto method = apfsIOKitMethod<bool (*)(IOService *, IOService *, IOOptionBits)>(service, 0x650);
    return method ? method(service, client, options) : service->terminateClient(client, options);
}

static bool
apfsIsParent(const IORegistryEntry *entry, IORegistryEntry *parent, const IORegistryPlane *plane, bool onlyChild = false)
{
    auto method = apfsIOKitMethod<bool (*)(const IORegistryEntry *, IORegistryEntry *, const IORegistryPlane *, bool)>(entry, 0x360);
    return method ? method(entry, parent, plane, onlyChild) : entry->isParent(parent, plane, onlyChild);
}

static void
apfsRegisterService(IOService *service, IOOptionBits options = 0)
{
    auto method = apfsIOKitMethod<void (*)(IOService *, IOOptionBits)>(service, 0x5e0);
    if (method) {
        method(service, options);
    } else {
        service->registerService(options);
    }
}

static bool
apfsTerminate(IOService *service, IOOptionBits options = 0)
{
    auto method = apfsIOKitMethod<bool (*)(IOService *, IOOptionBits)>(service, 0x630);
    return method ? method(service, options) : service->terminate(options);
}

static IOReturn
apfsRequestProbe(IOService *service, IOOptionBits options)
{
    auto method = apfsIOKitMethod<IOReturn (*)(IOService *, IOOptionBits)>(service, 0x758);
    return method ? method(service, options) : service->requestProbe(options);
}

static bool
apfsLockArbitration(IOService *service, bool required = true)
{
    auto method = apfsIOKitMethod<bool (*)(IOService *, bool)>(service, 0x640);
    return method ? method(service, required) : service->lockForArbitration(required);
}

static void
apfsUnlockArbitration(IOService *service)
{
    auto method = apfsIOKitMethod<void (*)(IOService *)>(service, 0x648);
    if (method) {
        method(service);
    } else {
        service->unlockForArbitration();
    }
}

static void
apfsApplyToInterested(IOService *service, const OSSymbol *type,
    OSObjectApplierFunction action, void *context)
{
    using Method = void (*)(IOService *, const OSSymbol *, OSObjectApplierFunction, void *);
    auto method = apfsIOKitMethod<Method>(service, 0x790);
    if (method) {
        method(service, type, action, context);
    } else {
        service->applyToInterested(type, action, context);
    }
}

static void
apfsApplyToClients(IOService *service, IOServiceApplierFunction action, void *context)
{
    using Method = void (*)(IOService *, IOServiceApplierFunction, void *);
    auto method = apfsIOKitMethod<Method>(service, 0x788);
    if (method) {
        method(service, action, context);
    } else {
        service->applyToClients(action, context);
    }
}

static void
apfsApplyToChildren(const IORegistryEntry *entry, IORegistryEntryApplierFunction action,
    void *context, const IORegistryPlane *plane)
{
    using Method = void (*)(const IORegistryEntry *, IORegistryEntryApplierFunction,
        void *, const IORegistryPlane *);
    auto method = apfsIOKitMethod<Method>(entry, 0x348);
    if (method) {
        method(entry, action, context, plane);
    } else {
        entry->applyToChildren(action, context, plane);
    }
}

static IOReturn
apfsMessage(IOService *service, UInt32 type, IOService *provider, void *argument)
{
    using Method = IOReturn (*)(IOService *, UInt32, IOService *, void *);
    auto method = apfsIOKitMethod<Method>(service, 0x760);
    return method ? method(service, type, provider, argument)
                  : service->message(type, provider, argument);
}

static IOReturn
apfsMessageClient(IOService *service, UInt32 type, OSObject *client, void *argument,
    vm_size_t argSize = 0)
{
    using Method = IOReturn (*)(IOService *, UInt32, OSObject *, void *, vm_size_t);
    auto method = apfsIOKitMethod<Method>(service, 0x768);
    return method ? method(service, type, client, argument, argSize)
                  : service->messageClient(type, client, argument, argSize);
}

static IOReturn
apfsMessageClients(IOService *service, UInt32 type, void *argument = nullptr,
    vm_size_t argSize = 0)
{
    using Method = IOReturn (*)(IOService *, UInt32, void *, vm_size_t);
    auto method = apfsIOKitMethod<Method>(service, 0x770);
    return method ? method(service, type, argument, argSize)
                  : service->messageClients(type, argument, argSize);
}

static void
apfsApplyToParents(const IORegistryEntry *entry, IORegistryEntryApplierFunction action,
    void *context, const IORegistryPlane *plane)
{
    using Method = void (*)(const IORegistryEntry *, IORegistryEntryApplierFunction,
        void *, const IORegistryPlane *);
    auto method = apfsIOKitMethod<Method>(entry, 0x330);
    if (method) {
        method(entry, action, context, plane);
    } else {
        entry->applyToParents(action, context, plane);
    }
}

static bool
apfsInPlane(const IORegistryEntry *entry, const IORegistryPlane *plane = nullptr)
{
    using Method = bool (*)(const IORegistryEntry *, const IORegistryPlane *);
    auto method = apfsIOKitMethod<Method>(entry, 0x368);
    return method ? method(entry, plane) : entry->inPlane(plane);
}

static OSDictionary *
apfsDictionaryWithProperties(const IORegistryEntry *entry)
{
    auto method = apfsIOKitMethod<OSDictionary *(*)(const IORegistryEntry *)>(entry, 0x310);
    return method ? method(entry) : entry->dictionaryWithProperties();
}

static IOService *
apfsGetProvider(const IOService *service)
{
    auto method = apfsIOKitMethod<IOService *(*)(const IOService *)>(service, 0x6b0);
    return method ? method(service) : service->getProvider();
}

extern "C" const uintptr_t _ZTV14AppleAPFSMedia[];

static bool
apfsMediaRegistryReceiver(const IORegistryEntry *entry)
{
    return *reinterpret_cast<const uintptr_t *>(entry)
        == reinterpret_cast<uintptr_t>(_ZTV14AppleAPFSMedia + 2);
}

static bool
apfsAttachToParent(IORegistryEntry *entry, IORegistryEntry *parent, const IORegistryPlane *plane)
{
    using Method = bool (*)(IORegistryEntry *, IORegistryEntry *, const IORegistryPlane *);
#ifdef RAVYN_LEGACY_IOKIT_PAC_BRIDGE
    auto method = apfsAuthenticatedIOKitMethod<Method>(entry, 0x378, 0xb4bb);
#else
    auto method = apfsIOKitMethod<Method>(entry, 0x378);
#endif
    return method ? method(entry, parent, plane) : entry->attachToParent(parent, plane);
}

static void
apfsDetachFromParent(IORegistryEntry *entry, IORegistryEntry *parent, const IORegistryPlane *plane)
{
    using Method = void (*)(IORegistryEntry *, IORegistryEntry *, const IORegistryPlane *);
#ifdef RAVYN_LEGACY_IOKIT_PAC_BRIDGE
    auto method = apfsAuthenticatedIOKitMethod<Method>(entry, 0x380, 0x8ffc);
#else
    auto method = apfsIOKitMethod<Method>(entry, 0x380);
#endif
    if (method) {
        method(entry, parent, plane);
    } else {
        entry->detachFromParent(parent, plane);
    }
}

#ifdef RAVYN_LEGACY_IOKIT_PAC_BRIDGE
static void
apfsRemoveRegistryProperty(IORegistryEntry *entry, const OSSymbol *key)
{
    using Method = void (*)(IORegistryEntry *, const OSSymbol *);
    auto method = apfsAuthenticatedIOKitMethod<Method>(entry, 0x2b0, 0xacb1);
    if (method) {
        method(entry, key);
    } else {
        entry->removeProperty(key);
    }
}

static void
apfsSetEntryName(IORegistryEntry *entry, const OSSymbol *name, const IORegistryPlane *plane)
{
    using Method = void (*)(IORegistryEntry *, const OSSymbol *, const IORegistryPlane *);
    auto method = apfsAuthenticatedIOKitMethod<Method>(entry, 0x3c8, 0x848a);
    if (method) {
        method(entry, name, plane);
    } else {
        entry->setName(name, plane);
    }
}

static void
apfsSetEntryLocation(IORegistryEntry *entry, const OSSymbol *location, const IORegistryPlane *plane)
{
    using Method = void (*)(IORegistryEntry *, const OSSymbol *, const IORegistryPlane *);
    auto method = apfsAuthenticatedIOKitMethod<Method>(entry, 0x3e8, 0x3025);
    if (method) {
        method(entry, location, plane);
    } else {
        entry->setLocation(location, plane);
    }
}

static const OSSymbol *
apfsCopyEntryLocation(const IORegistryEntry *entry, const IORegistryPlane *plane)
{
    using Method = const OSSymbol *(*)(const IORegistryEntry *, const IORegistryPlane *);
    auto method = apfsAuthenticatedIOKitMethod<Method>(entry, 0x3e0, 0xc257);
    return method ? method(entry, plane) : entry->copyLocation(plane);
}

static bool
apfsAttachToChild(IORegistryEntry *entry, IORegistryEntry *child, const IORegistryPlane *plane)
{
    using Method = bool (*)(IORegistryEntry *, IORegistryEntry *, const IORegistryPlane *);
    auto method = apfsAuthenticatedIOKitMethod<Method>(entry, 0x388, 0xb5b9);
    return method ? method(entry, child, plane) : entry->attachToChild(child, plane);
}

static void
apfsDetachFromChild(IORegistryEntry *entry, IORegistryEntry *child, const IORegistryPlane *plane)
{
    using Method = void (*)(IORegistryEntry *, IORegistryEntry *, const IORegistryPlane *);
    auto method = apfsAuthenticatedIOKitMethod<Method>(entry, 0x390, 0x8764);
    if (method) {
        method(entry, child, plane);
    } else {
        entry->detachFromChild(child, plane);
    }
}
#endif

static IOReturn
apfsGetResources(IOService *service)
{
    auto method = apfsIOKitMethod<IOReturn (*)(IOService *)>(service, 0x6f8);
    return method ? method(service) : service->getResources();
}

static IOService *
apfsCopyClientWithCategory(IOService *service, const OSSymbol *category)
{
    auto method = apfsIOKitMethod<IOService *(*)(IOService *, const OSSymbol *)>(service, 0x440);
    return method ? method(service, category) : service->copyClientWithCategory(category);
}

static OSIterator *
apfsGetClientIterator(const IOService *service)
{
    auto method = apfsIOKitMethod<OSIterator *(*)(const IOService *)>(service, 0x6d8);
    return method ? method(service) : service->getClientIterator();
}

static OSIterator *
apfsGetChildIterator(const IORegistryEntry *entry, const IORegistryPlane *plane)
{
    auto method = apfsIOKitMethod<OSIterator *(*)(const IORegistryEntry *, const IORegistryPlane *)>(entry, 0x340);
    return method ? method(entry, plane) : entry->getChildIterator(plane);
}

static bool
apfsMatchPropertyTable(IOService *service, OSDictionary *table, SInt32 *score)
{
    using Method = bool (*)(IOService *, OSDictionary *, SInt32 *);
#ifdef RAVYN_LEGACY_IOKIT_PAC_BRIDGE
    auto method = apfsAuthenticatedIOKitMethod<Method>(service, 0x668, 0xa27f);
#else
    auto method = apfsIOKitMethod<Method>(service, 0x668);
#endif
    return method ? method(service, table, score) : service->matchPropertyTable(table, score);
}

#ifdef RAVYN_LEGACY_IOKIT_PAC_BRIDGE
static bool
apfsMatchPropertyTable(IOService *service, OSDictionary *table)
{
    using Method = bool (*)(IOService *, OSDictionary *);
    auto method = apfsAuthenticatedIOKitMethod<Method>(service, 0x670, 0xc4f9);
    return method ? method(service, table) : service->matchPropertyTable(table);
}
#endif

static bool
apfsSetRegistryProperty(IORegistryEntry *entry, const OSSymbol *key, OSObject *value)
{
    using Method = bool (*)(IORegistryEntry *, const OSSymbol *, OSObject *);
    auto method = apfsIOKitMethod<Method>(entry, 0x278);
    return method ? method(entry, key, value) : entry->setProperty(key, value);
}

static bool
apfsSetRegistryProperty(IORegistryEntry *entry, const char *key, OSObject *value)
{
    using Method = bool (*)(IORegistryEntry *, const char *, OSObject *);
    auto method = apfsIOKitMethod<Method>(entry, 0x288);
    return method ? method(entry, key, value) : entry->setProperty(key, value);
}

static IONotifier *
apfsRegisterInterest(IOService *anchor, const OSSymbol *type,
    IOServiceInterestHandler action, void *target, void *parameter = nullptr)
{
    using Method = IONotifier *(*)(IOService *, const OSSymbol *,
        IOServiceInterestHandler, void *, void *);
    auto method = apfsIOKitMethod<Method>(anchor, 0x778);
    return method ? method(anchor, type, action, target, parameter)
                  : anchor->registerInterest(type, action, target, parameter);
}


static OSCollection *
apfsCopyPropertyDictionary(OSDictionary *dict)
{
    auto method = apfsIOKitMethod<OSCollection *(*)(OSDictionary *, OSDictionary *)>(dict, 0x188);
    return method ? method(dict, nullptr) : dict->copyCollection();
}

// Registry RPCs must preserve the donor receiver's virtual ABI just as
// kernel matching does. APFS.framework enumerates volumes through these RPCs.
static OSIterator *
apfsGetParentIterator(const IORegistryEntry *entry, const IORegistryPlane *plane)
{
    using Method = OSIterator *(*)(const IORegistryEntry *, const IORegistryPlane *);
    auto method = apfsIOKitMethod<Method>(entry, 0x328);
    return method ? method(entry, plane) : entry->getParentIterator(plane);
}

static const char *
apfsEntryLocation(const IORegistryEntry *entry, const IORegistryPlane *plane)
{
    using Method = const char *(*)(const IORegistryEntry *, const IORegistryPlane *);
#ifdef RAVYN_LEGACY_IOKIT_PAC_BRIDGE
    auto method = apfsAuthenticatedIOKitMethod<Method>(entry, 0x3d8, 0x3540);
#else
    auto method = apfsIOKitMethod<Method>(entry, 0x3d8);
#endif
    return method ? method(entry, plane) : entry->getLocation(plane);
}

static const char *
apfsEntryName(const IORegistryEntry *entry, const IORegistryPlane *plane)
{
    using Method = const char *(*)(const IORegistryEntry *, const IORegistryPlane *);
#ifdef RAVYN_LEGACY_IOKIT_PAC_BRIDGE
    auto method = apfsAuthenticatedIOKitMethod<Method>(entry, 0x3a8, 0x0c9c);
#else
    auto method = apfsIOKitMethod<Method>(entry, 0x3a8);
#endif
    return method ? method(entry, plane) : entry->getName(plane);
}

static OSObject *
apfsCopyEntryProperty(const IORegistryEntry *entry, const char *key,
    const IORegistryPlane *plane, IOOptionBits options)
{
    using Method = OSObject *(*)(const IORegistryEntry *, const char *,
        const IORegistryPlane *, IOOptionBits);
    auto method = apfsIOKitMethod<Method>(entry, 0x138);
    return method ? method(entry, key, plane, options) : entry->copyProperty(key, plane, options);
}

#ifdef _IOKIT_IOUSERCLIENT_H

static IOService *
apfsUserClientGetService(IOUserClient *client)
{
    using Method = IOService *(*)(IOUserClient *);
    auto method = apfsIOKitMethod<Method>(client, 0x930);
    return method ? method(client) : client->getService();
}

static IOExternalMethod *
apfsGetExternalMethodForIndex(IOUserClient *client, UInt32 index)
{
    using Method = IOExternalMethod *(*)(IOUserClient *, UInt32);
    auto method = apfsIOKitMethod<Method>(client, 0x960);
    return method ? method(client, index) : client->getExternalMethodForIndex(index);
}

static IOExternalMethod *
apfsGetTargetAndMethodForIndex(IOUserClient *client, IOService **targetP, UInt32 index)
{
    using Method = IOExternalMethod *(*)(IOUserClient *, IOService **, UInt32);
    auto method = apfsIOKitMethod<Method>(client, 0x970);
    return method ? method(client, targetP, index)
                  : client->getTargetAndMethodForIndex(targetP, index);
}

static IOExternalTrap *
apfsGetTargetAndTrapForIndex(IOUserClient *client, IOService **targetP, UInt32 index)
{
    using Method = IOExternalTrap *(*)(IOUserClient *, IOService **, UInt32);
    auto method = apfsIOKitMethod<Method>(client, 0x988);
    return method ? method(client, targetP, index)
                  : client->getTargetAndTrapForIndex(targetP, index);
}

static bool
apfsInitWithTask3(IOUserClient *client, task_t owningTask, void *securityID,
    UInt32 type)
{
    using Method = bool (*)(IOUserClient *, task_t, void *, UInt32);
    auto method = apfsIOKitMethod<Method>(client, 0x918);
    return method ? method(client, owningTask, securityID, type)
                  : client->initWithTask(owningTask, securityID, type);
}

static IOReturn
apfsNewUserClient4(IOService *service, task_t owningTask, void *securityID,
    UInt32 type, IOUserClient **handler)
{
    using Method = IOReturn (*)(IOService *, task_t, void *, UInt32,
        IOUserClient **);
    auto method = apfsIOKitMethod<Method>(service, 0x7a8);
    return method ? method(service, owningTask, securityID, type, handler)
                  : service->newUserClient(owningTask, securityID, type, handler);
}

static bool
apfsInitWithTask(IOUserClient *client, task_t owningTask, void *securityID,
    UInt32 type, OSDictionary *properties)
{
    using Method = bool (*)(IOUserClient *, task_t, void *, UInt32,
        OSDictionary *);
    auto method = apfsIOKitMethod<Method>(client, 0x910);
    return method ? method(client, owningTask, securityID, type, properties)
                  : client->initWithTask(owningTask, securityID, type, properties);
}
static IOReturn
apfsNewUserClient(IOService *service, task_t owningTask, void *securityID,
    UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
    using Method = IOReturn (*)(IOService *, task_t, void *, UInt32,
        OSDictionary *, IOUserClient **);
    auto method = apfsIOKitMethod<Method>(service, 0x7a0);
    return method ? method(service, owningTask, securityID, type, properties, handler)
                  : service->newUserClient(owningTask, securityID, type, properties, handler);
}

static IOReturn
apfsExternalMethod(IOUserClient *client, uint32_t selector,
    IOExternalMethodArguments *arguments,
    IOExternalMethodDispatch *dispatch = nullptr,
    OSObject *target = nullptr, void *reference = nullptr)
{
    using Method = IOReturn (*)(IOUserClient *, uint32_t,
        IOExternalMethodArguments *, IOExternalMethodDispatch *,
        OSObject *, void *);
    auto method = apfsIOKitMethod<Method>(client, 0x880);
    return method ? method(client, selector, arguments, dispatch, target, reference)
                  : client->externalMethod(selector, arguments, dispatch, target, reference);
}

static IOReturn
apfsClientClose(IOUserClient *client)
{
    using Method = IOReturn (*)(IOUserClient *);
    auto method = apfsIOKitMethod<Method>(client, 0x920);
    return method ? method(client) : client->clientClose();
}

static IOReturn
apfsClientDied(IOUserClient *client)
{
    using Method = IOReturn (*)(IOUserClient *);
    auto method = apfsIOKitMethod<Method>(client, 0x928);
    return method ? method(client) : client->clientDied();
}

static IOReturn
apfsRegisterNotificationPort(IOUserClient *client, mach_port_t port,
    UInt32 type, io_user_reference_t refCon)
{
    using Method = IOReturn (*)(IOUserClient *, mach_port_t, UInt32,
        io_user_reference_t);
    auto method = apfsIOKitMethod<Method>(client, 0x888);
    return method ? method(client, port, type, refCon)
                  : client->registerNotificationPort(port, type, refCon);
}

static IOReturn
apfsRegisterNotificationPort32(IOUserClient *client, mach_port_t port,
    UInt32 type, UInt32 refCon)
{
    using Method = IOReturn (*)(IOUserClient *, mach_port_t, UInt32, UInt32);
    auto method = apfsIOKitMethod<Method>(client, 0x938);
    return method ? method(client, port, type, refCon)
                  : client->registerNotificationPort(port, type, refCon);
}

static IOReturn
apfsConnectClient(IOUserClient *client, IOUserClient *other)
{
    using Method = IOReturn (*)(IOUserClient *, IOUserClient *);
    auto method = apfsIOKitMethod<Method>(client, 0x948);
    return method ? method(client, other) : client->connectClient(other);
}

static IOReturn
apfsClientMemoryForType(IOUserClient *client, UInt32 type,
    IOOptionBits *options, IOMemoryDescriptor **memory)
{
    using Method = IOReturn (*)(IOUserClient *, UInt32,
        IOOptionBits *, IOMemoryDescriptor **);
    auto method = apfsIOKitMethod<Method>(client, 0x950);
    return method ? method(client, type, options, memory)
                  : client->clientMemoryForType(type, options, memory);
}
static IOExternalMethodAction
apfsExternalMethodFunction(IOExternalMethodAction fn)
{
    uintptr_t raw = reinterpret_cast<uintptr_t>(fn);
    uintptr_t stripped = raw;
    __asm__ volatile(".arch_extension pauth\n\txpaci %0" : "+r"(stripped));
    if (stripped == raw) {
        return fn;
    }
    uintptr_t authed = raw;
    const uintptr_t modifier = 0xbcadULL;
    __asm__ volatile(".arch_extension pauth\n\tautia %0, %1" : "+r"(authed) : "r"(modifier));
    if (authed != stripped) {
        panic("Big Sur IOExternalMethodDispatch::function PAC auth failed: %p", fn);
    }
    return reinterpret_cast<IOExternalMethodAction>(authed);
}
#endif
