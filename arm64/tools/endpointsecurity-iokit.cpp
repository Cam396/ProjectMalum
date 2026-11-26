/* Host ABI entry points for the genuine Big Sur EndpointSecurity provider. */
#include <sys/types.h>
#include <sys/proc.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSString.h>
extern "C" OSKext *rvn_es_class_owner(OSDictionary *)
    __asm("__ZN6OSKext22withLegacyCodelessInfoEP12OSDictionary");
extern "C" int rvn_es_prepare(void);
extern "C" void ravyn_es_call_constructors(void);
extern "C" int esk_kext_start(void *, void *);
extern "C" int rvn_es_entitlement_bool(proc_t proc, const char *key, bool *result)
{
    if (!proc || !key || !result)
        return kIOReturnBadArgument;
    *result = false;
    OSObject *value = IOUserClient::copyClientEntitlement(proc_task(proc), key);
    if (!value)
        return kIOReturnNotFound;
    OSBoolean *boolean = OSDynamicCast(OSBoolean, value);
    IOReturn error = boolean ? kIOReturnSuccess : kIOReturnBadArgument;
    if (boolean) *result = boolean->getValue();
    value->release();
    return error;
}
extern "C" int ravyn_native_endpointsecurity_init(void)
{
    int error = rvn_es_prepare();
    if (error) return error;
    // Code is statically linked; this is its personality/class-owner record.
    OSDictionary *info = OSDictionary::withCapacity(4);
    if (!info) return kIOReturnNoMemory;
    const char *keys[] = {"CFBundleIdentifier", "CFBundleVersion",
                         "CFBundlePackageType", "_CodelessKextBundlePath"};
    const char *values[] = {"com.apple.iokit.EndpointSecurity", "1", "KEXT",
                            "/System/Library/Extensions/EndpointSecurity.kext"};
    for (unsigned i=0;i<4;i++) {
        OSString *value = OSString::withCString(values[i]);
        if (!value) { info->release(); return kIOReturnNoMemory; }
        info->setObject(keys[i], value);
        value->release();
    }
    static OSKext *owner;
    owner = rvn_es_class_owner(info);
    info->release();
    if (!owner) return kIOReturnNoResources;
    void *handle = OSMetaClass::preModLoad("com.apple.iokit.EndpointSecurity");
    if (!handle) return kIOReturnNoMemory;
    ravyn_es_call_constructors();
    error = OSMetaClass::postModLoad(handle);
    if (error) return error;
    error = esk_kext_start(nullptr, nullptr);
    IOLog("RAVYN_ES: original kext start returned 0x%x\n", error);
    return error;
}
