#!/usr/bin/env python3
"""Build and package the isolated APFS-enabled Recovery kernel and profile for ravynOS ARM64."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shlex
import shutil
import subprocess

HERE = Path(__file__).resolve().parent
ARM = HERE.parent
ROOT = ARM.parent
NATIVE = ARM / "build/recovery-native-sandbox-85"
UTIL = ARM / "build/recovery-utilities-88"
APFS_BUILD = ARM / "build/recovery-apfs-01"
IMAGES = ARM / "images"
XNU = ARM / "build/xnu/DEVELOPMENT_ARM64_BCM2837"
TC = ROOT / "build/Toolchains/Default.xctoolchain/usr"
STEM = "kernel-recovery-85-native-quarantine-objects-hardware"
SOURCE = NATIVE / "libiosurface-native-surface.a"
ARCHIVE = UTIL / "libiosurface-with-pl050.a"
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--name", required=True, help="Name of a fresh APFS Recovery profile")
parser.add_argument("--adapt-probe", action="store_true", help="Use the isolated host IOMedia probe adapter")
parser.add_argument("--endpointsecurity", action="store_true",
                    help="Link the genuine Big Sur EndpointSecurity provider and hook backports")
parser.add_argument("--installed-native-policies", action="store_true", help="Use the pinned full-OS trust cache and original native policies")
parser.add_argument("--legacy-iokit-data-pointers", action="store_true", help="Diagnostic ARM64 host data-pointer ABI; keep kernel code PAC and EL0 PAC enabled")
parser.add_argument("--trace-libkern-allocations", action="store_true",
                    help="Log a bounded sample of large libkern allocations in this private candidate")
parser.add_argument("--trace-iosurface-allocation", action="store_true",
                    help="Report bounded IOSurface allocation reject reasons and properties")
parser.add_argument("--iosurface-144m", action="store_true",
                    help="Allow the 144 MiB IOSurface requests observed in installed Big Sur Setup Assistant")
parser.add_argument("--iokit-pageable-144m", action="store_true",
                    help="Allow larger ARM IOKit pageable mappings in this private candidate")
parser.add_argument("--standard-userclient-names", action="store_true",
                    help="Use real Apple IOUserClient class names (IOSurfaceRootUserClient, IOMobileFramebufferUserClient) and log MAC iokit-open denials")
parser.add_argument("--trace-iomfb-content", action="store_true",
                    help="Record sampled scanout and source layer content in a private candidate")
parser.add_argument("--fix-iomfb-swap-wait", action="store_true",
                    help="Fix IOMobileFramebuffer selector 6 swap_wait completion tracking across >16 swaps and modes 0/1/poll")
parser.add_argument("--plain-arm64-el1", action="store_true",
                    help="Link-time strip all EL1 arm64e PAC opcodes 1:1 to plain ARMv8.2-A for Cortex-A76 / Pi 5")
options = parser.parse_args()
if options.iokit_pageable_144m and not options.iosurface_144m:
    parser.error("--iokit-pageable-144m requires --iosurface-144m")
if options.installed_native_policies and not options.endpointsecurity:
    parser.error("--installed-native-policies requires --endpointsecurity")
library_directory = APFS_BUILD / "host-media-probe" if options.adapt_probe else APFS_BUILD
APFS_LIB = library_directory / "libapfs_kernel.a"
OUT_PROFILE_NAME = options.name
if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_-]*", OUT_PROFILE_NAME):
    parser.error("profile name must contain only letters, digits, underscores, or hyphens")
out_profile_dir = IMAGES / OUT_PROFILE_NAME
if out_profile_dir.exists():
    parser.error(f"profile already exists: {out_profile_dir}")
OUTPUT = APFS_BUILD / OUT_PROFILE_NAME
OUTPUT.mkdir(exist_ok=True)
CANDIDATE = OUTPUT / "kernel-recovery-apfs.candidate"

assert APFS_LIB.exists(), f"APFS library missing: {APFS_LIB}"
assert ARCHIVE.exists(), f"Storage/pointer archive missing: {ARCHIVE}"

print("Step 1: Generate builtin-info-apfs.xml...")
src_xml = ARM / "build/runtime/storage/builtin-info.xml"
apfs_plist = ARM / "build/recovery-base-full-01/files/System/Library/Extensions/apfs.kext/Contents/Info.plist"
out_xml = OUTPUT / "builtin-info-apfs.xml"

base_data = src_xml.read_bytes().rstrip(b"\x00 \t\r\n")
entries = plistlib.loads(base_data)
apfs_dict = plistlib.loads(apfs_plist.read_bytes())

apfs_personalities = apfs_dict.get("IOKitPersonalities", {})
# Big Sur's ARM boot helper finds XART by traversing the actual GPT iSC
# partition. Recovery's donor personality only advertises ordinary APFS.
# Both are APFS physical stores and must attach through the same provider.
isc_hint = {"Content Hint": "69646961-6700-11AA-AA11-00306543ECAC"}
container_match = apfs_personalities["AppleAPFSContainerScheme"]["IOPropertyMatch"]
if isc_hint not in container_match:
    container_match.append(isc_hint)
for p_name, p_val in apfs_personalities.items():
    p_val["CFBundleIdentifier"] = "com.apple.kernel"

apfs_entry = {
    "CFBundleDevelopmentRegion": apfs_dict.get("CFBundleDevelopmentRegion", "English"),
    "CFBundleExecutable": apfs_dict.get("CFBundleExecutable", "apfs"),
    "CFBundleIdentifier": "com.apple.kernel",
    "CFBundleInfoDictionaryVersion": apfs_dict.get("CFBundleInfoDictionaryVersion", "6.0"),
    "CFBundleName": apfs_dict.get("CFBundleName", "apfs"),
    "CFBundlePackageType": apfs_dict.get("CFBundlePackageType", "KEXT"),
    "CFBundleShortVersionString": apfs_dict.get("CFBundleShortVersionString", "1677.141.2"),
    "CFBundleSignature": apfs_dict.get("CFBundleSignature", "????"),
    "CFBundleVersion": apfs_dict.get("CFBundleVersion", "1677.141.2"),
    "IOKitPersonalities": apfs_personalities,
}
entries.append(apfs_entry)
if options.endpointsecurity:
    es_info = plistlib.loads((ARM / "build/endpointsecurity-01/Info.plist").read_bytes())
    es_entry = {key: value for key, value in es_info.items()
                if not key.startswith("_") and key != "OSBundleLibraries"}
    es_entry["CFBundleIdentifier"] = "com.apple.kernel"
    for personality in es_entry["IOKitPersonalities"].values():
        personality["CFBundleIdentifier"] = "com.apple.kernel"
        personality["CFBundleIdentifierKernel"] = "com.apple.kernel"
        personality.pop("IOPersonalityPublisher", None)
    entries.append(es_entry)

out_xml.write_bytes(plistlib.dumps(entries, fmt=plistlib.FMT_XML))
print(f"Generated {out_xml} with {len(entries)} kext entries.")

print("Step 2: Prepare and compile kern_ravyn_rootless.c with APFS startup hook...")
rootless_src = ROOT / "src/ravynos/Kernel/xnu/bsd/kern/kern_ravyn_rootless.c"
patched_src = OUTPUT / "kern_ravyn_rootless.c"
content = rootless_src.read_text()

hook_target = "void\nravyn_rootless_compat_init(void)\n{"
hook_code = """void
ravyn_rootless_compat_init(void)
{
#if defined(__arm64__) && defined(ARM64_BOARD_CONFIG_BCM2837)
	extern int ravyn_native_apfs_init(void);
	int apfs_enabled = 1;
	PE_parse_boot_argn("ravyn_apfs", &apfs_enabled, sizeof(apfs_enabled));
	if (apfs_enabled) {
		ravyn_native_apfs_init();
	}
#endif"""

assert hook_target in content, "Could not find hook_target in kern_ravyn_rootless.c"
content = content.replace(hook_target, hook_code if not options.installed_native_policies else hook_target)
if options.legacy_iokit_data_pointers:
    content += "\nint ravyn_apfs_use_unsigned_host_c_tables(void) { return 1; }\n"
patched_src.write_text(content)

patched_obj = OUTPUT / "kern_ravyn_rootless.o"
rootless_cmd = [
    "/usr/bin/clang", "-DARM64_BOARD_CONFIG_BCM2837", "-target", "aarch64-apple-darwin19.6",
    "-mcpu=cortex-a53", "-include", str(ARM / "build/include/TargetConditionals.h"),
    "-DRAVYN_ARM64_STATIC_IOGRAPHICS=1", "-DRAVYN_ARM64_STATIC_IOSTORAGE=1",
    "-c", "-g", "-nostdinc", "-w", "-ferror-limit=10000", "-fno-builtin", "-fblocks",
    "-fno-common", "-fsigned-bitfields", "-fmerge-all-constants", "-fno-stack-clash-protection",
    "-fno-stack-check", "-mno-stack-arg-probe", "-mmacosx-version-min=10.15",
    "-DXNU_TARGET_OS_OSX", "-DPLATFORM_MacOSX", "-DAPPLE", "-DKERNEL", "-DKERNEL_PRIVATE",
    "-DXNU_KERNEL_PRIVATE", "-DPRIVATE", "-D__MACHO__=1", "-Dvolatile=__volatile", "-DMACH",
    "-DNO_DIRECT_RPC", "-DAH_ALL_CRYPTO", "-DTRAFFIC_MGT", "-DMULTICAST", "-DTCP_DROP_SYNFIN",
    "-DICMP_BANDLIM", "-DPSYNCH", "-DFLOW_DIVERT", "-DNECP", "-DCONTENT_FILTER",
    "-DPACKET_MANGLER", "-DOLD_SEMWAIT_SIGNAL", "-DCONFIG_WORKQUEUE", "-DNAMEDSTREAMS",
    "-DCONFIG_MNT_ROOTSNAP", "-DCONFIG_ROSV_STARTUP", "-DCONFIG_FIRMLINKS", "-DCONFIG_NFS_GSS", "-DCONFIG_NETBOOT", "-DIPSEC", "-DIPSEC_ESP",
    "-DCRYPTO_SHA2", "-DCONFIG_KN_HASHSIZE=48", "-DCONFIG_NC_HASH=2048", "-DCONFIG_VFS_NAMES=3072",
    "-DCONFIG_MAX_CLUSTERS=4", "-DCONFIG_MIN_NBUF=80", "-DCONFIG_MIN_NIOBUF=64",
    "-DCONFIG_NMBCLUSTERS=((1024 * 256) / MCLBYTES)", "-DCONFIG_TCBHASHSIZE=128",
    "-DCONFIG_ICMP_BANDLIM=50", "-DCONFIG_AIO_MAX=20", "-DCONFIG_AIO_PROCESS_MAX=8",
    "-DCONFIG_AIO_THREAD_COUNT=2", "-DCONFIG_MAXVIFS=16", "-DCONFIG_MFCTBLSIZ=128",
    "-DCONFIG_MSG_BSIZE_REL=4096", "-DCONFIG_MSG_BSIZE_DEV=4096",
    "-DCONFIG_MSG_BSIZE=CONFIG_MSG_BSIZE_DEV", "-DCONFIG_IPC_TABLE_ENTRIES_STEPS=64",
    "-DCONFIG_EMBEDDED", "-DCONFIG_DYNAMIC_CODE_SIGNING", "-DCONFIG_ENFORCE_LIBRARY_VALIDATION",
    "-DCONFIG_CODE_DECRYPTION", "-DCONFIG_PROTECT", "-DCONFIG_MEMORYSTATUS", "-DCONFIG_JETSAM",
    "-DCONFIG_FREEZE", "-DCHECK_CS_VALIDATION_BITMAP", "-DCONFIG_PHANTOM_CACHE",
    "-DVM_PRESSURE_EVENTS", "-DCONFIG_SECLUDED_MEMORY", "-DCONFIG_BACKGROUND_QUEUE",
    "-DCONFIG_IOSCHED", "-DCONFIG_IO_ACCOUNTING", "-DIMPORTANCE_TRACE", "-DCONFIG_TELEMETRY",
    "-DCONFIG_PROC_UUID_POLICY", "-DCONFIG_COREDUMP", "-DCONFIG_VNGUARD", "-DIOKITCPP",
    "-DIOKITSTATS", "-DIOTRACKING", "-DCONFIG_SLEEP", "-DCONFIG_MAX_THREADS=64", "-DNO_KEXTD",
    "-DNO_KERNEL_HID", "-DLIBKERNCPP", "-DCONFIG_BLOCKS", "-DCONFIG_KEC_FIPS",
    "-DCONFIG_PERSONAS", "-DCONFIG_ZCACHE", "-DCONFIG_ZLEAKS", "-DCONFIG_TASK_ZONE_INFO",
    "-DKPERF", "-DKPC", "-DPGO", "-DMACH_BSD", "-DIOKIT", "-DCONFIG_THREAD_MAX=1536",
    "-DCONFIG_TASK_MAX=512", "-DCONFIG_ZONE_MAP_MIN=120586240",
    "-DCONFIG_ZLEAK_ALLOCATION_MAP_NUM=8192", "-DCONFIG_ZLEAK_TRACE_MAP_NUM=4096",
    "-DCONFIG_VC_PROGRESS_WHITE", "-DCONFIG_SCHED_TRADITIONAL", "-DCONFIG_SCHED_MULTIQ",
    "-DCONFIG_SCHED_TIMESHARE_CORE", "-DCONFIG_SCHED_DEFERRED_AST", "-DMACH_KDP",
    "-DCONFIG_SERIAL_KDP", "-DCONFIG_KDP_INTERACTIVE_DEBUGGING", "-DCONFIG_XNUPOST",
    "-DPROC_REF_DEBUG", "-DOS_REASON_DEBUG", "-DCONFIG_ATM", "-DCONFIG_COALITIONS",
    "-DCONFIG_SYSDIAGNOSE", "-DCONFIG_CSR", "-DSERIAL_CONSOLE", "-DVIDEO_CONSOLE",
    "-DCONFIG_REQUIRES_U32_MUNGING", "-DCONFIG_MACH_BRIDGE_RECV_TIME", "-DCONFIG_QUIESCE_COUNTER",
    "-DALTERNATE_DEBUGGER", "-DCONFIG_VNODES=1024", "-DCONFIG_FREEZE_SUSPENDED_MIN=4",
    "-DCONFIG_MACH_APPROXIMATE_TIME", "-DCONFIG_KERNEL_INTEGRITY", "-DINTERRUPT_MASKED_DEBUG=1",
    "-DCONFIG_PGTRACE", "-include", "meta_features.h", "-DDRIVER_PRIVATE", "-D_KERNEL_BUILD",
    "-DKERNEL_BUILD", "-DMACH_KERNEL", "-DBSD_BUILD", "-DBSD_KERNEL_PRIVATE", "-DLP64_DEBUG=0",
    "-Wno-cast-align", "-I.", "-I" + str(ROOT / "src/ravynos/Kernel/xnu/osfmk"),
    "-I" + str(ROOT / "src/ravynos/Kernel/xnu/bsd"), "-I" + str(ROOT / "src/ravynos/Kernel/xnu/libkern"),
    "-I" + str(ROOT / "src/ravynos/Kernel/xnu/osfmk/libsa"), "-I" + str(ROOT / "src/ravynos/Kernel/xnu/pexpert"),
    "-I" + str(ROOT / "src/ravynos/Kernel/xnu/iokit"), "-I" + str(ROOT / "src/ravynos/Kernel/xnu/security"),
    "-I" + str(ROOT / "src/ravynos/Kernel/xnu/"), "-I" + str(ARM / "build/xnu/EXPORT_HDRS/"),
    "-I" + str(ARM / "build/xnu/EXPORT_HDRS/osfmk"), "-I" + str(ARM / "build/xnu/EXPORT_HDRS/bsd"),
    "-I" + str(ARM / "build/xnu/EXPORT_HDRS/libkern"), "-I" + str(ARM / "build/xnu/EXPORT_HDRS/iokit"),
    "-I" + str(ARM / "build/xnu/EXPORT_HDRS/pexpert"), "-I" + str(ARM / "build/xnu/EXPORT_HDRS/libsa"),
    "-I" + str(ARM / "build/xnu/EXPORT_HDRS/security"), "-I" + str(ARM / "build/xnu/EXPORT_HDRS/san"),
    "-I" + str(ROOT / "src/ravynos/Kernel/xnu/EXTERNAL_HEADERS"),
    "-I" + str(ROOT / "build/Developer/Platforms/ravynOS.platform/Developer/SDKs/ravynOS.sdk/usr/local/include/kernel"),
    str(patched_src),
    "-o", str(patched_obj),
]
subprocess.run(rootless_cmd, cwd=XNU / "bsd/DEVELOPMENT", check=True)
print(f"Compiled {patched_obj}")

# A detached vnode on the recycle lists has no mount. Under APFS template
# population, the reliable-media heuristic must defer it without dereferencing
# a null mount. Keep the change isolated until the reclaim stress test passes.
vfs_subr_source = ROOT / "src/ravynos/Kernel/xnu/bsd/vfs/vfs_subr.c"
vfs_subr_text = vfs_subr_source.read_text()
reliable_old = "vnode_on_reliable_media(vnode_t vp)\n{"
reliable_new = reliable_old + "\n\tif (vp == NULLVP || vp->v_mount == NULL) {\n\t\treturn FALSE;\n\t}"
assert vfs_subr_text.count(reliable_old) == 1
vfs_subr_patched = OUTPUT / "vfs_subr.c"
vfs_subr_text = vfs_subr_text.replace(reliable_old, reliable_new)
if options.legacy_iokit_data_pointers:
    old = "int\nvfs_mountroot(void)"
    new = """extern struct vfstable *apfs_vfsconf;
extern int apfs_vfsop_mountroot(mount_t, vnode_t, vfs_context_t);

""" + old
    assert vfs_subr_text.count(old) == 1
    vfs_subr_text = vfs_subr_text.replace(old, new)
    old = "\t\t\terror = (*vfsp->vfc_mountroot)(mp, rootvp, ctx);"
    new = """
			if (vfsp == apfs_vfsconf) {
				/* The pinned APFS startup signs its mountroot callback with
				* key IA and the type discriminator 0xbcad. */
				uintptr_t entry = (uintptr_t)vfsp->vfc_mountroot;
				const uintptr_t discriminator = 0xbcad;
				__asm__ volatile(".arch_extension pauth\\n\\tautia %0, %1"
					: "+r"(entry) : "r"(discriminator));
				if (entry != (uintptr_t)apfs_vfsop_mountroot) {
					printf("RAVYN_APFS: mountroot callback authentication failed\\n");
					error = EAUTH;
				} else {
					error = ((int (*)(mount_t, vnode_t, vfs_context_t))entry)(mp, rootvp, ctx);
				}
			} else {
				error = (*vfsp->vfc_mountroot)(mp, rootvp, ctx);
			}"""
    assert vfs_subr_text.count(old) == 1
    new = new.strip("\n")
    vfs_subr_text = vfs_subr_text.replace(old, new)
vfs_subr_patched.write_text(vfs_subr_text)
vfs_subr_obj = OUTPUT / "vfs_subr.o"
vfs_subr_cmd = [str(vfs_subr_patched) if x == str(patched_src) else
               str(vfs_subr_obj) if x == str(patched_obj) else x for x in rootless_cmd]
subprocess.run(vfs_subr_cmd, cwd=XNU / "bsd/DEVELOPMENT", check=True)

# CS_SIGNED records the presence of an accepted signature; it is not a
# platform-trust flag. Without native AMFI supplying this bookkeeping bit,
# IOUserClient hides even the successfully loaded entitlement blob.
mach_loader_source = ROOT / "src/ravynos/Kernel/xnu/bsd/kern/mach_loader.c"
mach_loader_text = mach_loader_source.read_text()
signed_old = "result->csflags |= blob->csb_flags;"
signed_new = "result->csflags |= blob->csb_flags | CS_SIGNED;"
assert mach_loader_text.count(signed_old) == 1
mach_loader_patched = OUTPUT / "mach_loader.c"
mach_loader_patched.write_text(mach_loader_text.replace(signed_old, signed_new))
mach_loader_obj = OUTPUT / "mach_loader.o"
mach_loader_cmd = [str(mach_loader_patched) if x == str(patched_src) else
                   str(mach_loader_obj) if x == str(patched_obj) else x for x in rootless_cmd]
subprocess.run(mach_loader_cmd, cwd=XNU / "bsd/DEVELOPMENT", check=True)
import importlib.util as _ilu_et
_et_spec = _ilu_et.spec_from_file_location("installed_exit_trace", HERE / "installed_exit_trace.py")
_et_mod = _ilu_et.module_from_spec(_et_spec); _et_spec.loader.exec_module(_et_mod)
bsd_exit_replacements = _et_mod.build(ROOT, OUTPUT, XNU, rootless_cmd, patched_src, patched_obj)

registry_source = ROOT / "src/ravynos/Kernel/xnu/iokit/Kernel/IORegistryEntry.cpp"
registry_text = registry_source.read_text()
registry_text = registry_text.replace(
    '#include "IOKitKernelInternal.h"',
    '#include "IOKitKernelInternal.h"\n#include "apfs-registry-dispatch.h"',
    1,
)
for name, dispatch in (
    ("wrap2", "Get"),
    ("wrap4", "Get"),
    ("wrap5", "Copy"),
):
    start = registry_text.index(f"#define {name}(")
    end = registry_text.index("\n\n", start)
    body = registry_text[start:end]
    body = body.replace("type, constant)", "type, constant, slot)", 1)
    body = body.replace(f"{dispatch.lower()}Property( aKey )", f"registry{dispatch}Property(this, aKey, slot)")
    body = body.replace(f"entry->registry{dispatch}Property(this, aKey, slot)", f"registry{dispatch}Property(entry, aKey, slot)")
    registry_text = registry_text[:start] + body + registry_text[end:]
    for typ, get_slot, copy_slot in (
        ("OSSymbol", "0x2c8", "0x2f8"),
        ("OSString", "0x2d0", "0x300"),
        ("char", "0x2d8", "0x308"),
    ):
        old = f"{name}(const {typ}, const)"
        assert registry_text.count(old) == 1, old
        slot = get_slot if dispatch == "Get" else copy_slot
        registry_text = registry_text.replace(old, f"{name}(const {typ}, const, {slot})")
for typ in ("OSString", "char"):
    start = registry_text.index(f"IORegistryEntry::getProperty( const {typ} * aKey) const")
    end = registry_text.index("\n}", start)
    body = registry_text[start:end]
    assert body.count("getProperty( tmpKey )") == 1
    registry_text = (
        registry_text[:start]
        + body.replace("getProperty( tmpKey )", "registryGetProperty(this, tmpKey, 0x2c8)")
        + registry_text[end:]
    )
if options.adapt_probe:
    media_init = "IORegistryEntry::init( OSDictionary * dict )\n{"
    media_property = "IORegistryEntry::setProperty( const OSSymbol * aKey, OSObject * anObject)\n{"
    assert registry_text.count(media_init) == registry_text.count(media_property) == 1
    registry_text = registry_text.replace(
        media_init,
        media_init + """
    if (apfsMediaRegistryReceiver(this)) {
        const auto options = dict ? dict->OSCollection::setOptions(0, 0) : 0;
        IOLog("RAVYN_APFS: media registry init dict=%p options=%x old=%p\\n",
            dict, options, fPropertyTable);
    }
""",
    )
    registry_text = registry_text.replace(
        media_property,
        media_property + """
    if (apfsMediaRegistryReceiver(this) && fPropertyTable) {
        IOLog("RAVYN_APFS: media property table=%p options=%x key=%p\\n",
            fPropertyTable, fPropertyTable->OSCollection::setOptions(0, 0), aKey);
    }
""",
    )
    old = "OSCollection *snapshotProperties = getPropertyTable()->copyCollection();"
    assert registry_text.count(old) == 1
    registry_text = registry_text.replace(
        old, "OSCollection *snapshotProperties = apfsCopyPropertyDictionary(getPropertyTable());")
    for old, new, count in (
        ("getPropertyTable()->getCapacity());", "getPropertyTable()->OSDictionary::getCapacity());", 1),
        ("ret = setProperty( tmpKey, ", "ret = apfsSetRegistryProperty(this, tmpKey, ", 6),
        ("bool makeImmutable = (coll && inPlane());", "bool makeImmutable = (coll && apfsInPlane(this));", 1),
    ):
        assert registry_text.count(old) == count, old
        registry_text = registry_text.replace(old, new)
if options.legacy_iokit_data_pointers:
    a = registry_text.index("IORegistryEntry::init( OSDictionary * dict )")
    b = registry_text.index("\nbool\nIORegistryEntry::init( IORegistryEntry * old", a)
    body = registry_text[a:b]
    for old, new in [
        ("dict->setOptions(0, 0)", "dict->OSCollection::setOptions(0, 0)"),
        ("dict->copyCollection()", "apfsCopyPropertyDictionary(dict)"),
        ("dict->retain()", "apfsObjectRetain(dict)"),
        ("getProperty( gIONameKey)", "registryGetProperty(this, gIONameKey, 0x2c8)"),
        ("setName( sym)", "IORegistryEntry::setName(sym)"),
    ]:
        assert old in body, old
        body = body.replace(old, new)
    registry_text = registry_text[:a] + body + registry_text[b:]
if options.legacy_iokit_data_pointers:
    old = "entry = copyParentEntry( plane );"
    assert registry_text.count(old) == 1
    registry_text = registry_text.replace(old, "entry = apfsCopyParentEntry(this, plane);")
    for old, new in (
        ("parent->attachToChild( this, plane )", "apfsAttachToChild(parent, this, plane)"),
        ("child->attachToParent( this, plane )", "apfsAttachToParent(child, this, plane)"),
        ("parent->detachFromChild( this, plane )", "apfsDetachFromChild(parent, this, plane)"),
        ("child->detachFromParent( this, plane )", "apfsDetachFromParent(child, this, plane)"),
        ("detachFromParent( parent, plane );", "apfsDetachFromParent(this, parent, plane);"),
    ):
        assert registry_text.count(old) == 1, old
        registry_text = registry_text.replace(old, new)
    for old, new, count in (
        ("removeProperty( tmpKey );", "apfsRemoveRegistryProperty(this, tmpKey);", 2),
        ("setName( sym, plane );", "apfsSetEntryName(this, sym, plane);", 2),
        ("setLocation( sym, plane );", "apfsSetEntryLocation(this, sym, plane);", 1),
        ("sym = copyLocation( plane );", "sym = apfsCopyEntryLocation(this, plane);", 1),
        ("compName = getName( plane );", "compName = apfsEntryName(this, plane);", 1),
        ("loc = getLocation( plane )", "loc = apfsEntryLocation(this, plane)", 1),
        ("str = getLocation( plane );", "str = apfsEntryLocation(this, plane);", 1),
        ("str = entry->getName( plane );", "str = apfsEntryName(entry, plane);", 1),
        ("(getMetaClass())->getClassName()", "apfsObjectMetaClass(this)->getClassName()", 2),
        ("entry = copyChildEntry( plane );", "entry = this->IORegistryEntry::copyChildEntry( plane );", 1),
        ("parent = entry->getParentEntry( plane );", "parent = apfsGetParentEntry(entry, plane);", 1),
        ("stack = OSArray::withCapacity( getDepth( plane ));", "stack = OSArray::withCapacity( this->IORegistryEntry::getDepth( plane ));", 1),
        ("oneDepth = one->getDepth( plane );", "oneDepth = one->IORegistryEntry::getDepth( plane );", 1),
        ("ok = entry->getPathComponent( nextComp + 1, &compLen, plane );", "ok = entry->IORegistryEntry::getPathComponent( nextComp + 1, &compLen, plane );", 1),
        ("result = compareName( string, matched );", "result = this->IORegistryEntry::compareName( string, matched );", 1),
        ("const OSSymbol *    sym = copyName();", "const OSSymbol *    sym = this->IORegistryEntry::copyName();", 1),
    ):
        assert registry_text.count(old) == count, old
        registry_text = registry_text.replace(old, new)
    receiver = r'([A-Za-z_][A-Za-z_0-9]*(?:\[[^\]\n]+\])?(?:(?:\.|->)[A-Za-z_][A-Za-z_0-9]*(?:\[[^\]\n]+\])?)*)'
    for method, adapter in [('retain','apfsObjectRetain'),('release','apfsObjectRelease')]:
        registry_text = re.sub(receiver+r'->'+method+r'\(\)', lambda m:adapter+'('+m[1]+')', registry_text)
    registry_text = re.sub(r"(?m)^([ 	]+)retain\(\);", lambda m: m.group(1) + "apfsObjectRetain(this);", registry_text)
    registry_text = re.sub(r"(?m)^([ 	]+)release\(\);", lambda m: m.group(1) + "apfsObjectRelease(this);", registry_text)
patched_registry = OUTPUT / "IORegistryEntry.cpp"
patched_registry.write_text(registry_text)
registry_obj = OUTPUT / "IORegistryEntry.cpo"
registry_flags = json.loads((ARM / "logs/iohid-embedded-commands.json").read_text())[0]
registry_flags = registry_flags[:registry_flags.index("-c")]
if options.endpointsecurity:
    registry_flags.append("-DRAVYN_ES_PROVIDER=1")
if options.legacy_iokit_data_pointers:
    registry_flags.append("-DRAVYN_LEGACY_IOKIT_PAC_BRIDGE=1")

subprocess.run(
    registry_flags
    + ["-I", str(registry_source.parent), "-I", str(HERE), "-Wno-everything",
       "-c", str(patched_registry), "-o", str(registry_obj)],
    check=True,
)

service_source = registry_source.with_name("IOService.cpp")
service_text = service_source.read_text()
service_replacements = {
    '#include "IOKitKernelInternal.h"':
        '#include "IOKitKernelInternal.h"\n#include "apfs-registry-dispatch.h"',
    "inst->attach( this )": "apfsAttach(inst, this)",
    "client = copyClientWithCategory(category);":
        "client = apfsCopyClientWithCategory(this, category);",
    "prop1 = copyProperty(gIORematchPersonalityKey);":
        "prop1 = registryCopyProperty(this, gIORematchPersonalityKey, 0x2f8);",
    "prop2 = copyProperty(gIORematchCountKey);":
        "prop2 = registryCopyProperty(this, gIORematchCountKey, 0x2f8);",
    "inst->probe( this, &score )": "apfsProbe(inst, this, &score)",
    "inst->detach( this )": "apfsDetach(inst, this)",
    "service->attach( this )": "apfsAttach(service, this)",
    "service->start(this)": "apfsStart(service, this)",
    "service->copyProperty(gIOUserServerNameKey)":
        "registryCopyProperty(service, gIOUserServerNameKey, 0x2f8)",
    "resourcesProp = copyProperty( gIOResourceMatchKey );":
        "resourcesProp = registryCopyProperty(this, gIOResourceMatchKey, 0x2f8);",
}
for old, new in service_replacements.items():
    expected = 2 if old.startswith("resourcesProp =") else 1
    assert service_text.count(old) == expected, old
    service_text = service_text.replace(old, new)
for old in ("service->detach(this)", "service->detach( this )"):
    service_text = service_text.replace(old, "apfsDetach(service, this)")
attach_start = service_text.index("IOService::attach( IOService * provider )")
attach_end = service_text.index("IOService::getServiceRoot", attach_start)
attach_body = service_text[attach_start:attach_end]
for old, new in (
    ("attachToParent(provider, gIOServicePlane)", "apfsAttachToParent(this, provider, gIOServicePlane)"),
    ("(void) getProvider();", "(void) apfsGetProvider(this);"),
    ("provider->lockForArbitration();", "apfsLockArbitration(provider);"),
    ("provider->unlockForArbitration();", "apfsUnlockArbitration(provider);"),
):
    assert attach_body.count(old) == 1, old
    attach_body = attach_body.replace(old, new)
service_text = service_text[:attach_start] + attach_body + service_text[attach_end:]
detach_start = service_text.index("IOService::detach( IOService * provider )")
detach_end = service_text.index("IOService::registerService(", detach_start)
detach_body = service_text[detach_start:detach_end]
for old, new in (
    ("\n\tlockForArbitration();", "\n\tapfsLockArbitration(this);"),
    ("\n\tunlockForArbitration();", "\n\tapfsUnlockArbitration(this);"),
    ("getProvider()", "apfsGetProvider(this)"),
    ("provider->lockForArbitration( true )", "apfsLockArbitration(provider)"),
    ("provider->unlockForArbitration();", "apfsUnlockArbitration(provider);"),
    ("newProvider->lockForArbitration();", "apfsLockArbitration(newProvider);"),
    ("newProvider->unlockForArbitration();", "apfsUnlockArbitration(newProvider);"),
    ("detachFromParent( provider, gIOServicePlane );", "apfsDetachFromParent(this, provider, gIOServicePlane);"),
):
    assert old in detach_body, old
    detach_body = detach_body.replace(old, new)
service_text = service_text[:detach_start] + detach_body + service_text[detach_end:]
for start_marker, end_marker in (
    ("IOService::startMatching( IOOptionBits options )", "IOService::startDeferredMatches("),
    ("IOService::doServiceMatch( IOOptionBits options )", "IOService::_adjustBusy("),
    ("IOService::adjustBusy( SInt32 delta )", "IOService::waitQuiet( uint64_t timeout )"),
    ("IOService::copyNotifiers(const OSSymbol * type,", "IOService::getState("),
    ("IOService::probeCandidates( OSOrderedSet * matches )", "\n}\n"),
    ("IOService::registerInterestForNotifier(", "static void\ncleanInterestList("),
    ("IOService::setTerminateDefer(IOService * provider, bool defer)", "IOService::waitToBecomeTerminateThread("),
    ("IOService::terminatePhase1( IOOptionBits options )", "IOService::setTerminateDefer(IOService * provider, bool defer)"),
    ("IOService::scheduleTerminatePhase2( IOOptionBits options )", "IOService::terminateThread("),
    ("IOService::didTerminate( IOService * provider, IOOptionBits options, bool * defer )", "IOService::actionWillStop("),
    ("IOService::actionWillStop( IOService * victim, IOOptionBits options,", "IOService::terminateWorker("),
    ("IOService::requestTerminate( IOService * provider, IOOptionBits options )", "IOService::terminatePhase1( IOOptionBits options )"),
    ("IOService::terminateWorker( IOOptionBits options )", "IOService::finalize( IOOptionBits options )"),
    ("IOService::finalize( IOOptionBits options )", "\n#undef tailQ"),
):
    matching_start = service_text.index(start_marker)
    matching_end = service_text.index(end_marker, matching_start)
    matching_body = service_text[matching_start:matching_end]
    if start_marker.startswith("IOService::registerInterestForNotifier"):
        matching_body = matching_body.replace(
            "copyProperty( typeOfInterest )", "registryCopyProperty(this, typeOfInterest, 0x2f8)")
        matching_body = matching_body.replace(
            "setProperty( typeOfInterest, notifyList)", "apfsSetRegistryProperty(this, typeOfInterest, notifyList)")
    if start_marker.startswith("IOService::doServiceMatch"):
        assert matching_body.count("kIOReturnSuccess == getResources()") == 1
        matching_body = matching_body.replace(
            "kIOReturnSuccess == getResources()", "kIOReturnSuccess == apfsGetResources(this)")
    for old, new in (
        ("provider->lockForArbitration();", "apfsLockArbitration(provider);"),
        ("provider->unlockForArbitration();", "apfsUnlockArbitration(provider);"),
        ("victim->lockForArbitration( true )", "apfsLockArbitration(victim, true)"),
        ("victim->lockForArbitration(true)", "apfsLockArbitration(victim, true)"),
        ("client->lockForArbitration(true)", "apfsLockArbitration(client, true)"),
        ("client->unlockForArbitration();", "apfsUnlockArbitration(client);"),
        ("victim->lockForArbitration();", "apfsLockArbitration(victim);"),
        ("victim->unlockForArbitration();", "apfsUnlockArbitration(victim);"),
        ("provider->lockForArbitration( true )", "apfsLockArbitration(provider, true)"),
        ("lockForArbitration( true )", "apfsLockArbitration(this, true)"),
        ("lockForArbitration();", "apfsLockArbitration(this);"),
        ("unlockForArbitration();", "apfsUnlockArbitration(this);"),
        ("client->requestTerminate( victim, options )", "apfsRequestTerminate(client, victim, options)"),
        ("client->willTerminate( victim, options )", "apfsWillTerminate(client, victim, options)"),
        ("victim->willTerminate( provider, options )", "apfsWillTerminate(victim, provider, options)"),
        ("client->didTerminate( victim, options, &defer )", "apfsDidTerminate(client, victim, options, &defer)"),
        ("victim->didTerminate( provider, options, &defer )", "apfsDidTerminate(victim, provider, options, &defer)"),
        ("victim->finalize( options );", "apfsFinalize(victim, options);"),
        ("client->stop( provider );", "apfsStop(client, provider);"),
        ("provider->isChild( client, gIOServicePlane )", "apfsIsChild(provider, client, gIOServicePlane)"),
        ("victim->getClient()", "apfsGetClient(victim)"),
        ("victim->getProviderIterator()", "apfsGetProviderIterator(victim)"),
        ("getProviderIterator()", "apfsGetProviderIterator(this)"),
        ("provider->isOpen( client )", "apfsIsOpen(provider, client)"),
        ("provider->close( client )", "apfsClose(provider, client)"),
        ("provider->isOpen( this )", "apfsIsOpen(provider, this)"),
        ("provider->close( this )", "apfsClose(provider, this)"),
        ("client->detach( provider );", "apfsDetach(client, provider);"),
        ("stop( provider );", "apfsStop(this, provider);"),
        ("detach( provider );", "apfsDetach(this, provider);"),
        ("isParent( provider, gIOServicePlane, true)", "apfsIsParent(this, provider, gIOServicePlane, true)"),
        ("provider->terminateClient(", "apfsTerminateClient(provider, "),
        ("getProvider()", "apfsGetProvider(this)"),
    ):
        matching_body = re.sub(r"(?<![a-zA-Z0-9_])" + re.escape(old), new, matching_body)
    service_text = service_text[:matching_start] + matching_body + service_text[matching_end:]
busy_start = service_text.index("IOService::_adjustBusy( SInt32 delta )")
busy_end = service_text.index("IOService::adjustBusy(", busy_start)
busy_body = service_text[busy_start:busy_end]
for old, new in (
    ("next->lockForArbitration();", "apfsLockArbitration(next);"),
    ("next->unlockForArbitration();", "apfsUnlockArbitration(next);"),
    ("next->getProvider()", "apfsGetProvider(next)"),
):
    assert busy_body.count(old) == 1, old
    busy_body = busy_body.replace(old, new)
service_text = service_text[:busy_start] + busy_body + service_text[busy_end:]
client_start = service_text.index("IOService::copyClientWithCategory( const OSSymbol * category )")
client_end = service_text.index("IOService::getClientWithCategory(", client_start)
client_body = service_text[client_start:client_end]
for old, new in (
    ("iter = getClientIterator();", "iter = apfsGetClientIterator(this);"),
    ("service->getProperty( gIOMatchCategoryKey )",
     "registryGetProperty(service, gIOMatchCategoryKey, 0x2c8)"),
):
    assert client_body.count(old) == 1, old
    client_body = client_body.replace(old, new)
service_text = service_text[:client_start] + client_body + service_text[client_end:]
for old, new in (
    ("return getChildIterator( gIOServicePlane);",
     "return apfsGetChildIterator(this, gIOServicePlane);"),
    ("match = where->matchPropertyTable( table, &score );",
     "match = apfsMatchPropertyTable(where, table, &score);"),
    ("where = where->getProvider();", "where = apfsGetProvider(where);"),
):
    assert old in service_text, old
    service_text = service_text.replace(old, new)

if options.adapt_probe:
    for old, new, count in (
        ("0 != (kIOServiceInactiveState & getState())",
         "0 != (kIOServiceInactiveState & apfsGetState(this))", 1),
        ("dict = dictionaryWithProperties();", "dict = apfsDictionaryWithProperties(this);", 2),
        ("prop = target->copyProperty(typeOfInterest);",
         "prop = registryCopyProperty(target, typeOfInterest, 0x2f8);", 1),
        ("applyToClients((IOServiceApplierFunction) applier, context );",
         "apfsApplyToClients(this, (IOServiceApplierFunction) applier, context);", 1),
        ("applyToChildren((IORegistryEntryApplierFunction) applier,",
         "apfsApplyToChildren(this, (IORegistryEntryApplierFunction) applier,", 1),
        ("context->service->messageClient( context->type, object, (void *)(uintptr_t) context->options );",
         "apfsMessageClient(context->service, context->type, object, (void *)(uintptr_t) context->options);", 1),
        ("ret = service->message( type, this, argument );",
         "ret = apfsMessage(service, type, this, argument);", 1),
        ("ret = context->service->messageClient( context->type,\n\t    object, context->argument, context->argSize );",
         "ret = apfsMessageClient(context->service, context->type, object, context->argument, context->argSize);", 1),
        ("applyToInterested( gIOGeneralInterest,\n\t    &messageClientsApplier, &context );",
         "apfsApplyToInterested(this, gIOGeneralInterest, &messageClientsApplier, &context);", 1),
        ("ok = (kIOReturnSuccess == messageClient( kIOMessageServiceIsRequestingClose,",
         "ok = (kIOReturnSuccess == apfsMessageClient(this, kIOMessageServiceIsRequestingClose,", 1),
        ("applyToParents((IORegistryEntryApplierFunction) applier,",
         "apfsApplyToParents(this, (IORegistryEntryApplierFunction) applier,", 1),
        ("victim->messageClients( kIOMessageServiceIsTerminated, (void *)(uintptr_t) options );",
         "apfsMessageClients(victim, kIOMessageServiceIsTerminated, (void *)(uintptr_t) options);", 1),
        ("iter = victim->getClientIterator();",
         "iter = apfsGetClientIterator(victim);", 3),
        ("(iter = victim->getClientIterator())",
         "(iter = apfsGetClientIterator(victim))", 1),
        ("iter = getClientIterator();",
         "iter = apfsGetClientIterator(this);", 1),
        ("if (NULL == service->getProperty( gIOMatchCategoryKey ))",
         "if (NULL == registryGetProperty(service, gIOMatchCategoryKey, 0x2c8))", 1),
        ("prop = copyProperty(key);                   ",
         "prop = registryCopyProperty(this, key, 0x2f8); ", 1),
        ("obj = rematchProvider->copyProperty(gIORematchCountKey);",
         "obj = registryCopyProperty(rematchProvider, gIORematchCountKey, 0x2f8);", 1),
        ("rematchProps = copyProperty(gIOMatchedPersonalityKey);",
         "rematchProps = registryCopyProperty(this, gIOMatchedPersonalityKey, 0x2f8);", 1),
        ("parent = getProvider();",
         "parent = apfsGetProvider(this);", 1),
        ("OSObject * prop = where->copyProperty(gIOServiceLegacyMatchingRegistryIDKey);",
         "OSObject * prop = registryCopyProperty(where, gIOServiceLegacyMatchingRegistryIDKey, 0x2f8);", 1),
        ("prop = copyProperty(gIOUserClientClassKey);",
         "prop = registryCopyProperty(this, gIOUserClientClassKey, 0x2f8);", 1),
        ("if (kIOReturnSuccess == newUserClient( owningTask, securityID, type, handler ))",
         "if (kIOReturnSuccess == apfsNewUserClient4(this, owningTask, securityID, type, handler ))", 1),
        ("setProperty(gIOUserClientClassKey,\n\t\t\t\t    (OSObject *) userClientClass);",
         "apfsSetRegistryProperty(this, gIOUserClientClassKey, (OSObject *) userClientClass);", 1),
        ("if (!client->initWithTask(owningTask, securityID, type, properties))",
         "if (!apfsInitWithTask(client, owningTask, securityID, type, properties))", 1),
        ("if (!client->attach(this)) {\n\t\tclient->release();",
         "if (!apfsAttach(client, this)) {\n\t\tclient->release();", 1),
        ("if (!client->start(this)) {\n\t\tclient->detach(this);",
         "if (!apfsStart(client, this)) {\n\t\tapfsDetach(client, this);", 1),
        ("if ((wl = service->getWorkLoop())) {",
         "if ((wl = apfsGetWorkLoop(service))) {", 1),
        ("IOService *provider = getProvider();",
         "IOService *provider = apfsGetProvider(this);", 1),
        ("return provider->getWorkLoop();",
         "return apfsGetWorkLoop(provider);", 1),
        ("prop = copyProperty(gIOGeneralInterest);",
         "prop = registryCopyProperty(this, gIOGeneralInterest, 0x2f8);", 1),
        ("prop = copyProperty(gIOBusyInterest);",
         "prop = registryCopyProperty(this, gIOBusyInterest, 0x2f8);", 1),
        ("prop = copyProperty(gIOAppPowerStateInterest);",
         "prop = registryCopyProperty(this, gIOAppPowerStateInterest, 0x2f8);", 1),
        ("prop = copyProperty(gIOPriorityPowerStateInterest);",
         "prop = registryCopyProperty(this, gIOPriorityPowerStateInterest, 0x2f8);", 1),
        ("prop = copyProperty(gIOConsoleSecurityInterest);",
         "prop = registryCopyProperty(this, gIOConsoleSecurityInterest, 0x2f8);", 1),
        ("IOService::copyMatchingService( OSDictionary * matching )\n{\n\tIOService * service;\n\n\t// is a lock even needed?\n\tLOCKWRITENOTIFY();",
         "IOService::copyMatchingService( OSDictionary * matching )\n{\n\tIOService * service;\n\tstatic unsigned _rvn_cm_log = 0;\n\tbool _rvn_log = (++_rvn_cm_log <= 12);\n\tOSString * bsdNameObj = (_rvn_log && matching) ? OSDynamicCast(OSString, matching->getObject(\"IOBSDName\")) : NULL;\n\tif (_rvn_log) IOLog(\"RAVYN_APFS: copyMatchingService enter caller=%p bsd=%s\\n\", __builtin_return_address(0), bsdNameObj ? bsdNameObj->getCStringNoCopy() : \"<none>\");\n\tLOCKWRITENOTIFY();\n\tif (_rvn_log) IOLog(\"RAVYN_APFS: copyMatchingService locked\\n\");", 1),
        ("UNLOCKNOTIFY();\n\n\treturn service;\n}",
         "UNLOCKNOTIFY();\n\tif (_rvn_log) IOLog(\"RAVYN_APFS: copyMatchingService exit service=%p\\n\", service);\n\treturn service;\n}", 1),
    ):
        assert service_text.count(old) == count, old
        service_text = service_text.replace(old, new)

    old = "\n\t\t\t// create a copy now in case its modified during matching"
    assert service_text.count(old) == 1
    service_text = service_text.replace(old, """
            // AppleAPFSMedia is already the synthesized container device.
            // Its Whole property describes the logical disk, which has no
            // partition map. Leave APFS container and BSD client matching intact.
            if (apfsMediaRegistryReceiver(this)) {
                auto driverClass = OSDynamicCast(OSString, match->getObject(gIOClassKey));
                if (driverClass && (driverClass->isEqualTo("IOGUIDPartitionScheme")
                    || driverClass->isEqualTo("IOApplePartitionScheme")
                    || driverClass->isEqualTo("IOFDiskPartitionScheme")
                    || driverClass->isEqualTo("AppleAPFSContainerScheme"))) {
                    break;
                }
            }
""" + old)
    old = "match = dict->isEqualTo( nextDict, nextDict);"
    assert service_text.count(old) == 1
    service_text = service_text.replace(old, old + """
                    if (apfsMediaRegistryReceiver(this)) {
                        auto hint = OSDynamicCast(OSString, dict->getObject("Content Hint"));
                        auto driverClass = OSDynamicCast(OSString, table->getObject(gIOClassKey));
                        if (hint && driverClass) {
                            IOLog("RAVYN_APFS: %s content hint %s match=%d\\n",
                                driverClass->getCStringNoCopy(), hint->getCStringNoCopy(), match);
                        }
                    }
""")
    open_start = service_text.index("IOService::open(   IOService *")
    open_end = service_text.index("IOService::handleOpen(", open_start)
    open_body = service_text[open_start:open_end]
    for old, new in (
        ("applyToInterested( gIOGeneralInterest,", "apfsApplyToInterested(this, gIOGeneralInterest,"),
        ("lockForArbitration(false)", "apfsLockArbitration(this, false)"),
        ("\n\tlockForArbitration();", "\n\tapfsLockArbitration(this);"),
        ("self->lockForArbitration();", "apfsLockArbitration(self);"),
        ("\n\tunlockForArbitration();", "\n\tapfsUnlockArbitration(this);"),
        ("self->unlockForArbitration();", "apfsUnlockArbitration(self);"),
        ("ok = handleOpen( forClient, options, arg );",
         "auto method = apfsIOKitMethod<bool (*)(IOService *, IOService *, IOOptionBits, void *)>(this, 0x618);\n"
         "\t\tok = method ? method(this, forClient, options, arg) : handleOpen(forClient, options, arg);"),
        ("wasClosed = handleIsOpen( forClient );",
         "auto isOpen = apfsIOKitMethod<bool (*)(const IOService *, const IOService *)>(this, 0x628);\n"
         "\twasClosed = isOpen ? isOpen(this, forClient) : handleIsOpen(forClient);"),
        ("handleClose( forClient, options );",
         "auto method = apfsIOKitMethod<void (*)(IOService *, IOService *, IOOptionBits)>(this, 0x620);\n"
         "\t\tif (method) {\n\t\t\tmethod(this, forClient, options);\n\t\t} else {\n"
         "\t\t\thandleClose(forClient, options);\n\t\t}"),
        ("ok = handleIsOpen( forClient );",
         "auto method = apfsIOKitMethod<bool (*)(const IOService *, const IOService *)>(this, 0x628);\n"
         "\tok = method ? method(this, forClient) : handleIsOpen(forClient);"),
    ):
        assert old in open_body, old
        open_body = open_body.replace(old, new)
    service_text = service_text[:open_start] + open_body + service_text[open_end:]

patched_service = OUTPUT / "IOService.cpp"
if options.legacy_iokit_data_pointers:
    assert service_text.count("OSMetaClass::allocClassWithName(") == 2
    service_text = service_text.replace("OSMetaClass::allocClassWithName(", "apfsAllocClassWithName(")
patched_service.write_text(service_text)
if options.legacy_iokit_data_pointers:
    receiver = '([A-Za-z_][A-Za-z_0-9]*(?:\\[[^\\]\\n]+\\])?(?:(?:\\.|->)[A-Za-z_][A-Za-z_0-9]*(?:\\[[^\\]\\n]+\\])?)*)'
    for method, adapter in [('retain','apfsObjectRetain'),('release','apfsObjectRelease')]:
        service_text = re.sub(receiver+r'->'+method+r'\(\)', lambda m:adapter+'('+m[1]+')', service_text)
    service_text = service_text.replace("inst->getMetaClass()", "apfsObjectMetaClass(inst)")
    service_text = re.sub(r"(?<![>.:\w])getMetaClass\(\)", "apfsObjectMetaClass(this)", service_text)
    service_text = service_text.replace("matching->getMetaClass()", "apfsObjectMetaClass(matching)")

    parent_call = "parent->getParentEntry( gIOServicePlane)"
    assert service_text.count(parent_call) == 1
    service_text = service_text.replace(parent_call, "apfsGetParentEntry(parent, gIOServicePlane)")
    old_parent = "(IOService *) getParentEntry( gIOServicePlane)"
    assert service_text.count(old_parent) == 1
    service_text = service_text.replace(old_parent, "(IOService *) apfsGetParentEntry(this, gIOServicePlane)")
    old_debug = "inst->copyProperty(gIOKitDebugKey)"
    assert service_text.count(old_debug) == 1
    service_text = service_text.replace(old_debug, "registryCopyProperty(inst, gIOKitDebugKey, 0x2f8)")
    order_property = "service->copyProperty(key)"
    assert service_text.count(order_property) == 1
    service_text = service_text.replace(order_property, "registryCopyProperty(service, key, 0x2f8)")
    old_score = "newInst->setProperty( gIOProbeScoreKey, newPri )"
    assert service_text.count(old_score) == 1
    service_text = service_text.replace(old_score, "apfsSetRegistryProperty(newInst, gIOProbeScoreKey, newPri)")
    old = "inst->setName(symbol->getCStringNoCopy())"
    assert service_text.count(old) == 1
    service_text = service_text.replace(old, "inst->IORegistryEntry::setName(symbol)")
    old = "inst->setProperty( gIOMatchCategoryKey, (OSObject *) category )"
    assert service_text.count(old) == 1
    service_text = service_text.replace(old, "apfsSetRegistryProperty(inst, gIOMatchCategoryKey, (OSObject *)category)")
    for key in ("gIONameKey", "gIOMatchDeferKey", "gIOClassKey"):
        old = "inst->getProperty(" + key + ")"
        assert service_text.count(old) == 1
        service_text = service_text.replace(old, "registryGetProperty(inst, " + key + ", 0x2c8)")
    assert service_text.count("inst->init( props )") == 1
    service_text = service_text.replace("inst->init( props )", "apfsInit(inst, props)")
    service_text = service_text.replace("matching->serialize(s)", "apfsObjectSerialize(matching, s)")
    for old, new, count in (
        ("current->isEqualTo(_current)", "apfsObjectIsEqual(current, _current)", 1),
        ("current->serialize(s1)", "apfsObjectSerialize(current, s1)", 1),
        ("_current->serialize(s2)", "apfsObjectSerialize(_current, s2)", 1),
        ("value->isEqualTo(prop)", "apfsObjectIsEqual(value, prop)", 2),
        ("obj->isEqualTo(prop)", "apfsObjectIsEqual(obj, prop)", 1),
    ):
        assert service_text.count(old) == count, old
        service_text = service_text.replace(old, new)
    for s_old, s_new, s_cnt in (
        ("return getParentIterator( gIOServicePlane);", "return apfsGetParentIterator(this, gIOServicePlane);", 1),
        ("return (IOService *) getChildEntry( gIOServicePlane);", "return (IOService *) this->IORegistryEntry::getChildEntry( gIOServicePlane);", 1),
        ("if ((kIOReturnUnsupported == result) && (provider = getProvider())) {", "if ((kIOReturnUnsupported == result) && (provider = apfsGetProvider(this))) {", 1),
        ("match = compareNames( obj, changesOK ? &matched : NULL );", "match = this->IORegistryEntry::compareNames( obj, changesOK ? &matched : NULL );", 1),
        ("sym = copyLocation();", "sym = apfsCopyEntryLocation(this, 0);", 1),
    ):
        assert service_text.count(s_old) == s_cnt, s_old
        service_text = service_text.replace(s_old, s_new)
    old = "return matchPropertyTable(table);"
    assert service_text.count(old) == 1
    service_text = service_text.replace(old, "return apfsMatchPropertyTable(this, table);")
    for signature, slot in (("const char *", "0x308"), ("const OSString *", "0x300")):
        begin = service_text.index("IOService::compareProperty(")
        if signature == "const OSString *":
            begin = service_text.index("IOService::compareProperty(", begin + 1)
        end = service_text.index("\n}", begin)
        body = service_text[begin:end]
        assert signature in body and body.count("prop = copyProperty(key);") == 1
        body = body.replace("prop = copyProperty(key);", f"prop = registryCopyProperty(this, key, {slot});")
        service_text = service_text[:begin] + body + service_text[end:]
    for method in ("getObject", "setObject", "removeObject", "setOptions", "getCount"):
        service_text = service_text.replace("matching->"+method+"(", "matching->OSDictionary::"+method+"(")
    service_text = re.sub(r"(?m)^([ 	]+)retain\(\);", lambda m: m.group(1) + "apfsObjectRetain(this);", service_text)
    service_text = re.sub(r"(?m)^([ 	]+)release\(\);", lambda m: m.group(1) + "apfsObjectRelease(this);", service_text)
    patched_service.write_text(service_text)
service_obj = OUTPUT / "IOService.cpo"
service_flags = registry_flags.copy()
object_header = next(i for i, arg in enumerate(service_flags) if arg.endswith("/os/object.h"))
assert service_flags[object_header - 1] == "-include"
del service_flags[object_header - 1:object_header + 1]
service_config = XNU / "iokit/DEVELOPMENT"
config_defines = next(
    line.split("=", 1)[1]
    for line in (service_config / "Makefile").read_text().splitlines()
    if line.startswith("export CONFIG_DEFINES =")
)
subprocess.run(
    service_flags + shlex.split(config_defines)
    + ["-DIOKIT_KERNEL_PRIVATE", "-DDRIVERKIT_PRIVATE=1", "-DIOMATCHDEBUG=1",
       "-DIOALLOCDEBUG=1", "-DIOASSERT=1", "-DDRIVER_PRIVATE", "-DDEVELOPMENT",
       "-I", str(service_config), "-include", str(service_config / "meta_features.h"),
       "-I", str(service_source.parent), "-I", str(HERE), "-Wno-everything",
       "-I", str(ROOT / "src/ravynos/Kernel/xnu/EXTERNAL_HEADERS"),
       "-c", str(patched_service), "-o", str(service_obj)],
    check=True,
)

# Candidate-local IOPlatformExpert.cpo: add 'options' to RavynBCMPlatform::excludeList()
pe_source = ROOT / "src/ravynos/Kernel/xnu/iokit/Kernel/IOPlatformExpert.cpp"
pe_text = pe_source.read_text()
pe_old = """return "('chosen', 'memory', 'cpus', 'defaults')";"""
pe_new = """return "('chosen', 'memory', 'options', 'cpus', 'defaults')";"""
assert pe_old in pe_text
patched_pe = OUTPUT / "IOPlatformExpert.cpp"
patched_pe.write_text(pe_text.replace(pe_old, pe_new, 1))
pe_obj = OUTPUT / "IOPlatformExpert.cpo"
subprocess.run(
    service_flags + shlex.split(config_defines)
    + ["-DIOKIT_KERNEL_PRIVATE", "-DDRIVERKIT_PRIVATE=1", "-DIOMATCHDEBUG=1",
       "-DIOALLOCDEBUG=1", "-DIOASSERT=1", "-DDRIVER_PRIVATE", "-DDEVELOPMENT",
       "-I", str(service_config), "-include", str(service_config / "meta_features.h"),
       "-I", str(pe_source.parent), "-I", str(HERE), "-Wno-everything",
       "-I", str(ROOT / "src/ravynos/Kernel/xnu/EXTERNAL_HEADERS"),
       "-c", str(patched_pe), "-o", str(pe_obj)],
    check=True,
)

# Candidate-local IONVRAM.cpo: seed in-RAM CHRP common partition with prev-lang:kbd=en-US:0 and allow RAM writes
nvram_source = ROOT / "src/ravynos/Kernel/xnu/iokit/Kernel/IONVRAM.cpp"
nvram_text = nvram_source.read_text()
nvram_init_old = "\tinitProxyData();\n\n\treturn true;"
nvram_init_new = """\tinitProxyData();
\tif (_ofDict == NULL) {
\t\tbzero(_nvramImage, kIODTNVRAMImageSize);
\t\t_nvramImage[0] = 0x70;
\t\t((UInt16 *)_nvramImage)[1] = 0x100;
\t\tbcopy("common", _nvramImage + 4, 6);
\t\tbcopy("prev-lang:kbd=en-US:0", _nvramImage + 16, 22);
\t\t_nvramImage[0x1000] = 0x7f;
\t\t((UInt16 *)(_nvramImage + 0x1000))[1] = 0x100;
\t\tbcopy("wwwwwwwwwwww", _nvramImage + 0x1004, 12);
\t\tinitNVRAMImage();
\t\t_isProxied = true;
\t}

\treturn true;"""
assert nvram_init_old in nvram_text
nvram_text = nvram_text.replace(nvram_init_old, nvram_init_new, 1)
nvram_sync_old = """\tif (_nvramController != NULL) {
\t\treturn _nvramController->write(0, _nvramImage, kIODTNVRAMImageSize);
\t}

\treturn kIOReturnNotReady;"""
nvram_sync_new = """\tif (_nvramController != NULL) {
\t\treturn _nvramController->write(0, _nvramImage, kIODTNVRAMImageSize);
\t}

\treturn kIOReturnSuccess;"""
assert nvram_sync_old in nvram_text
nvram_text = nvram_text.replace(nvram_sync_old, nvram_sync_new, 1)
patched_nvram = OUTPUT / "IONVRAM.cpp"
patched_nvram.write_text(nvram_text)
nvram_obj = OUTPUT / "IONVRAM.cpo"
subprocess.run(
    service_flags + shlex.split(config_defines)
    + ["-DIOKIT_KERNEL_PRIVATE", "-DDRIVERKIT_PRIVATE=1", "-DIOMATCHDEBUG=1",
       "-DIOALLOCDEBUG=1", "-DIOASSERT=1", "-DDRIVER_PRIVATE", "-DDEVELOPMENT",
       "-I", str(service_config), "-include", str(service_config / "meta_features.h"),
       "-I", str(nvram_source.parent), "-I", str(HERE), "-Wno-everything",
       "-I", str(ROOT / "src/ravynos/Kernel/xnu/EXTERNAL_HEADERS"),
       "-c", str(patched_nvram), "-o", str(nvram_obj)],
    check=True,
)

if options.trace_libkern_allocations:
    def trace_capacity(text, class_name):
        marker = f"{class_name}::ensureCapacity(unsigned int newCapacity)\n{{"
        assert text.count(marker) == 1
        trace = f"""
    if (newCapacity >= (1U << 24)) {{
        static unsigned count;
        if (__atomic_fetch_add(&count, 1, __ATOMIC_RELAXED) < 16)
            IOLog("RAVYN_LIBKERN_CAPACITY {class_name} this=%p requested=%#x caller=%p\\n",
                this, newCapacity, __builtin_return_address(0));
    }}
"""
        return "#include <IOKit/IOLib.h>\n" + text.replace(marker, marker + trace, 1)

if options.adapt_probe:
    dictionary_source = ROOT / "src/ravynos/Kernel/xnu/libkern/c++/OSDictionary.cpp"
    dictionary_text = dictionary_source.read_text()
    if options.trace_libkern_allocations:
        dictionary_text = trace_capacity(dictionary_text, "OSDictionary")
    old = """if (count >= capacity && count >= ensureCapacity(count + 1)) {
        return false;
    }"""
    old = old.replace("        ", "\t\t").replace("    }", "\t}")
    assert dictionary_text.count(old) == 1
    dictionary_text = dictionary_text.replace(old, """if (count >= capacity) {
        extern const uintptr_t apfsDictionaryVTable[] __asm("_rvn_apfs_base___ZTV12OSDictionary");
        const auto table = *reinterpret_cast<const uintptr_t *>(this);
        const auto nextCapacity =
            table == reinterpret_cast<uintptr_t>(apfsDictionaryVTable + 2)
            ? OSDictionary::ensureCapacity(count + 1)
            : ensureCapacity(count + 1);
        if (count >= nextCapacity) {
            return false;
        }
    }""")
    if options.legacy_iokit_data_pointers:
        old = "dictionary[i].value->serialize(s)"
        assert dictionary_text.count(old) == 1
        dictionary_text = dictionary_text.replace(old, "apfsObjectSerialize(dictionary[i].value, s)")
        dictionary_text = '#include <IOKit/IOService.h>\n#include "apfs-registry-dispatch.h"\n' + dictionary_text
        for method, adapter in [('taggedRetain','apfsTaggedRetain'),('taggedRelease','apfsTaggedRelease')]:
            dictionary_text = re.sub(r'([A-Za-z_][A-Za-z_0-9]*(?:\[[^\]\n]+\])?(?:(?:\.|->)[A-Za-z_][A-Za-z_0-9]*)*)->'+method+r'\(', lambda m: adapter+'('+m[1]+', ', dictionary_text)
    if options.legacy_iokit_data_pointers:
        for method, adapter in [('retain','apfsObjectRetain'),('release','apfsObjectRelease')]:
            dictionary_text = re.sub(r'([A-Za-z_][A-Za-z_0-9]*(?:\[[^\]\n]+\])?(?:(?:\.|->)[A-Za-z_][A-Za-z_0-9]*)*)->'+method+r'\(\)', lambda m:adapter+'('+m[1]+')', dictionary_text)
    patched_dictionary = OUTPUT / "OSDictionary.cpp"
    patched_dictionary.write_text(dictionary_text)
    dictionary_obj = OUTPUT / "OSDictionary.cpo"
    subprocess.run(
        service_flags + shlex.split(config_defines)
        + ["-I", str(XNU / "libkern/DEVELOPMENT"), "-I", str(dictionary_source.parent),
           "-I", str(ROOT / "src/ravynos/Kernel/xnu/EXTERNAL_HEADERS"), "-Wno-everything",
           "-I", str(HERE), *(["-DRAVYN_ES_PROVIDER=1"] if options.endpointsecurity else []),
           "-c", str(patched_dictionary), "-o", str(dictionary_obj)],
        check=True,
    )

if options.adapt_probe:
    user_client_source = service_source.with_name("IOUserClient.cpp")
    user_client_text = user_client_source.read_text()
    include = "#include <IOKit/IOService.h>"
    assert include in user_client_text
    user_client_text = user_client_text.replace(
        include, include + '\n#include "apfs-registry-dispatch.h"', 1)
    for old, new, count in (
        ("notify = service->registerInterest( sym,", "notify = apfsRegisterInterest(service, sym,", 1),
        ("service->getState()", "apfsGetState(service)", 1),
        ("service->getBusyState()", "apfsGetBusyState(service)", 2),
        ("entry->serializeProperties(s)", "apfsSerializeProperties(entry, s)", 1),
        ("entry->getChildIterator(", "apfsGetChildIterator(entry, ", 1),
        ("entry->getParentIterator(", "apfsGetParentIterator(entry, ", 1),
        ("entry->getLocation( plane )", "apfsEntryLocation(entry, plane)", 1),
        ("entry->getName( plane)", "apfsEntryName(entry, plane)", 1),
        ("entry->copyProperty(property_name)", "registryCopyProperty(entry, property_name, 0x308)", 3),
        ("entry->copyProperty( property_name,", "apfsCopyEntryProperty(entry, property_name,", 1),
        ("entry->copyProperty(property_name,", "apfsCopyEntryProperty(entry, property_name,", 1),
    ):
        assert user_client_text.count(old) == count, old
        user_client_text = user_client_text.replace(old, new)

    for old, new in (
        ("ret = client->externalMethod( selector, &args );",
         """ret = apfsExternalMethod( client, selector, &args );
        if (apfsIOKitMethod<void (*)(void)>(client, 0)) {
            IOLog("RAVYN_APFS: RPC external selector=%u ret=%x in=%u out=%u\\n",
                selector, ret, args.structureInputSize, args.structureOutputSize);
            if (selector == 9 && args.structureOutput && args.structureOutputSize >= 2) {
                IOLog("RAVYN_APFS: role result=%u\\n", *(const uint16_t *)args.structureOutput);
            }
        }"""),
        ("*iterator = IOUserIterator::withIterator(apfsGetChildIterator(entry, ",
         """if (apfsIOKitMethod<void (*)(void)>(entry, 0)) {
            IOLog("RAVYN_APFS: RPC children class=%s plane=%s\\n",
                apfsObjectMetaClass(entry)->getClassName(), plane);
        }
        *iterator = IOUserIterator::withIterator(apfsGetChildIterator(entry, """),
        ("const char * cstr = apfsEntryLocation(entry, plane);",
         """const char * cstr = apfsEntryLocation(entry, plane);
        if (apfsIOKitMethod<void (*)(void)>(entry, 0)) {
            IOLog("RAVYN_APFS: RPC location class=%s value=%s\\n",
                apfsObjectMetaClass(entry)->getClassName(), cstr ? cstr : "<none>");
        }"""),
    ):
        assert user_client_text.count(old) == (3 if old.startswith("ret = client->externalMethod") else 1), old
        user_client_text = user_client_text.replace(old, new)
    if options.legacy_iokit_data_pointers:
        receiver = r'([A-Za-z_][A-Za-z_0-9]*(?:\[[^\]\n]+\])?(?:(?:\.|->)[A-Za-z_][A-Za-z_0-9]*(?:\[[^\]\n]+\])?)*)'
        for method, adapter in [('taggedRetain', 'apfsTaggedRetain'), ('taggedRelease', 'apfsTaggedRelease')]:
            user_client_text = re.sub(receiver + r'->' + method + r'\(', lambda m: adapter + '(' + m[1] + ', ', user_client_text)
        for method, adapter in [('retain', 'apfsObjectRetain'), ('release', 'apfsObjectRelease')]:
            user_client_text = re.sub(receiver + r'->' + method + r'\(\)', lambda m: adapter + '(' + m[1] + ')', user_client_text)
        for repl_old, repl_new, expected in (
            ("service->newUserClient( owningTask, (void *) owningTask,\n\t\t    connect_type, propertiesDict, &client );",
             "apfsNewUserClient(service, owningTask, (void *) owningTask,\n\t\t    connect_type, propertiesDict, &client );", 1),
            ("client->getProperty(kIOUserClientSharedInstanceKey)",
             "registryGetProperty(client, kIOUserClientSharedInstanceKey, 0x2d8)", 1),
            ("client->getProperty(kIOUserClientMessageAppSuspendedKey)",
             "registryGetProperty(client, kIOUserClientMessageAppSuspendedKey, 0x2d8)", 1),
            ("service->getProperty(kIOUserClientCrossEndianCompatibleKey)",
             "registryGetProperty(service, kIOUserClientCrossEndianCompatibleKey, 0x2d8)", 1),
            ("client->getProperty(kIOUserClientCrossEndianCompatibleKey)",
             "registryGetProperty(client, kIOUserClientCrossEndianCompatibleKey, 0x2d8)", 1),
            ("client->clientClose();", "apfsClientClose(client);", 2),
            ("RavynFramebufferTraceEnabled(getService())", "RavynFramebufferTraceEnabled(apfsUserClientGetService(this))", 1),
            ("theService = client->getService();", "theService = apfsUserClientGetService(client);", 1),
            ("RavynFramebufferTraceEnabled(client->getService())", "RavynFramebufferTraceEnabled(apfsUserClientGetService(client))", 1),
            ("getExternalMethodForIndex(index)", "apfsGetExternalMethodForIndex(this, index)", 1),
            ("getTargetAndMethodForIndex(&object, selector)", "apfsGetTargetAndMethodForIndex(this, &object, selector)", 1),
            ("userClient->getTargetAndTrapForIndex(&target, args->index)", "apfsGetTargetAndTrapForIndex(userClient, &target, args->index)", 1),
            ("client->setProperty(kIOUserClientCreatorKey, creatorName);", "apfsSetRegistryProperty(client, kIOUserClientCreatorKey, creatorName);", 1),
            ("ok &= initWithTask( owningTask, securityID, type );", "ok &= apfsInitWithTask3(this, owningTask, securityID, type );", 1),
            ("client->clientDied();", "apfsClientDied(client);", 1),
            ("uc->clientDied();", "apfsClientDied(uc);", 1),
            ("client->registerNotificationPort( port, notification_type,",
             "apfsRegisterNotificationPort(client, port, notification_type,", 2),
            ("return registerNotificationPort(port, type, (UInt32) refCon);",
             "return apfsRegisterNotificationPort32(this, port, type, (UInt32) refCon);", 1),
            ("ret = clientClose();", "ret = apfsClientClose(this);", 1),
            ("uc->isInactive()", "(apfsGetState(uc) & kIOServiceInactiveState)", 1),
            ("uc->message(kIOMessageTaskAppSuspendedChange, NULL);",
             "apfsMessage(uc, kIOMessageTaskAppSuspendedChange, NULL, NULL);", 1),
            ("uc->getName());", "apfsEntryName(uc, 0));", 1),
            ("err = clientMemoryForType((UInt32) type, &options, &memory );",
             "err = apfsClientMemoryForType(this, (UInt32) type, &options, &memory );", 1),
            ("client->connectClient( to )", "apfsConnectClient(client, to)", 1),
            ("client->clientMemoryForType((UInt32) memory_type, &options, &memory )",
             "apfsClientMemoryForType(client, (UInt32) memory_type, &options, &memory)", 1),
            ("err = (*dispatch->function)(target, reference, args);",
             "err = (*apfsExternalMethodFunction(dispatch->function))(target, reference, args);", 1),
            ("FAKE_STACK_FRAME(getMetaClass());",
             "FAKE_STACK_FRAME(apfsObjectMetaClass(this));", 1),
            ("strncpy( name, entry->getName(), sizeof(io_name_t));",
             "strncpy( name, apfsEntryName(entry, 0), sizeof(io_name_t));", 1),
            ("uc->getName(), task_is_app_suspended(task));",
             "apfsEntryName(uc, 0), task_is_app_suspended(task));", 1),
            ("if (obj->serialize( s )) {",
             "if (apfsObjectSerialize(obj, s)) {", 3),
            ("*retainCount = object->getRetainCount();",
             "*retainCount = object->OSObject::getRetainCount();", 1),
            ("*inPlane = entry->inPlane( IORegistryEntry::getPlane( plane ));",
             "*inPlane = entry->IORegistryEntry::inPlane( IORegistryEntry::getPlane( plane ));", 1),
            ("if (entry->getPath( path, &length, IORegistryEntry::getPlane( plane ))) {",
             "if (entry->IORegistryEntry::getPath( path, &length, IORegistryEntry::getPlane( plane ))) {", 1),
            ("if (entry->getPath(path, &length, IORegistryEntry::getPlane(plane))) {",
             "if (entry->IORegistryEntry::getPath(path, &length, IORegistryEntry::getPlane(plane))) {", 1),
            ("} else if (!entry->getPath(buf, &length, IORegistryEntry::getPlane(plane))) {",
             "} else if (!entry->IORegistryEntry::getPath(buf, &length, IORegistryEntry::getPlane(plane))) {", 1),
            ("obj = entry->copyPropertyKeys();",
             "obj = entry->IORegistryEntry::copyPropertyKeys();", 1),
            ("entry->removeProperty(sym);",
             "entry->IORegistryEntry::removeProperty(sym);", 1),
            ("*accumulated_busy_time = service->getAccumulatedBusyTime();",
             "*accumulated_busy_time = service->IOService::getAccumulatedBusyTime();", 1),
            ("return service->waitQuiet(timeoutNS);",
             "return service->IOService::waitQuiet(timeoutNS);", 1),
            ("if (service->getAuthorizationID() == authorizationID) {",
             "if (service->IOService::getAuthorizationID() == authorizationID) {", 1),
            ("*authorization_id = service->getAuthorizationID();",
             "*authorization_id = service->IOService::getAuthorizationID();", 1),
            ("return service->setAuthorizationID( authorization_id );",
             "return service->IOService::setAuthorizationID( authorization_id );", 1),
            ("*matches = service->passiveMatch( dict );",
             "*matches = service->IOService::passiveMatch( dict );", 1),
            ("map = client->mapClientMemory64( memory_type, into_task, flags, *address );",
             "map = client->IOUserClient::mapClientMemory64( memory_type, into_task, flags, *address );", 1),
        ):
            assert user_client_text.count(repl_old) == expected, repl_old
            user_client_text = user_client_text.replace(repl_old, repl_new)
        user_client_text = re.sub(receiver + r'->getMetaClass\(\)', lambda m: 'apfsObjectMetaClass(' + m[1] + ')', user_client_text)

    if options.standard_userclient_names:
        old_svc = 'if (mac_iokit_check_open_service(kauth_cred_get(), service, connect_type) != 0) {'
        new_svc = (
            'if (mac_iokit_check_open_service(kauth_cred_get(), service, connect_type) != 0) {\n'
            '\t\tstatic unsigned rvnSvcDenyLogs;\n'
            '\t\tif (__atomic_fetch_add(&rvnSvcDenyLogs, 1, __ATOMIC_RELAXED) < 32) {\n'
            '\t\t\tIOLog("RAVYN-MAC-IOKIT-SVC-DENY pid=%d service=%s type=%u\\n",\n'
            '\t\t\t    proc_selfpid(), apfsObjectMetaClass(service)->getClassName(), connect_type);\n'
            '\t\t}'
        )
        assert user_client_text.count(old_svc) == 1, "mac_iokit_check_open_service not found"
        user_client_text = user_client_text.replace(old_svc, new_svc, 1)

        old_uc = 'else if (0 != mac_iokit_check_open(kauth_cred_get(), client, connect_type)) {'
        new_uc = (
            'else if (0 != mac_iokit_check_open(kauth_cred_get(), client, connect_type)) {\n'
            '\t\t\t\tstatic unsigned rvnUcDenyLogs;\n'
            '\t\t\t\tif (__atomic_fetch_add(&rvnUcDenyLogs, 1, __ATOMIC_RELAXED) < 32) {\n'
            '\t\t\t\t\tIOLog("RAVYN-MAC-IOKIT-OPEN-DENY pid=%d class=%s type=%u\\n",\n'
            '\t\t\t\t\t    proc_selfpid(), apfsObjectMetaClass(client)->getClassName(), connect_type);\n'
            '\t\t\t\t}'
        )
        assert user_client_text.count(old_uc) == 1, "mac_iokit_check_open not found"
        user_client_text = user_client_text.replace(old_uc, new_uc, 1)
    patched_user_client = OUTPUT / "IOUserClient.cpp"
    patched_user_client.write_text(user_client_text)
    user_client_obj = OUTPUT / "IOUserClient.cpo"
    subprocess.run(
        service_flags + shlex.split(config_defines)
        + ["-DIOKIT_KERNEL_PRIVATE", "-DDRIVERKIT_PRIVATE=1", "-DDRIVER_PRIVATE",
           "-I", str(service_config), "-include", str(service_config / "meta_features.h"),
           "-I", str(user_client_source.parent), "-I", str(HERE), "-Wno-everything",
           "-I", str(ROOT / "src/ravynos/Kernel/xnu/EXTERNAL_HEADERS"),
           "-c", str(patched_user_client), "-o", str(user_client_obj)],
        check=True,
    )
    storage_archive = ARM / "build/runtime/storage/libiostorage_kernel.a"
    bsd_source = ROOT / "src/ravynos/Kernel/Extensions/IOStorageFamily/IOMediaBSDClient.cpp"
    bsd_text = bsd_source.read_text()
    bsd_text = bsd_text.replace(
        "#include <IOKit/storage/IOMediaBSDClient.h>",
        '#include <IOKit/storage/IOMediaBSDClient.h>\n#include "apfs-bsd-media-dispatch.h"',
        1,
    )
    for old, new in (
        ("service = service->getProvider()", "service = apfsGetProvider(service)"),
        ("minor->media->getProvider()", "apfsGetProvider(minor->media)"),
        ("media->waitQuiet( IOMEDIAWAITQUIET_IN_SECONDS )", "media->IOService::waitQuiet( IOMEDIAWAITQUIET_IN_SECONDS )"),
        ("minor->media->getPath(p, &l, gIODTPlane)", "minor->media->IORegistryEntry::getPath(p, &l, gIODTPlane)"),
        ("minor->media->copyProperty(", "minor->media->IORegistryEntry::copyProperty("),
        ("minor->media->getBase()", "minor->media->IOMedia::getBase()"),
        ("minor->media->stringFromReturn(status)", "minor->media->IOService::stringFromReturn(status)"),
        ("((IOMedia *)service)->isWhole()", "apfsMediaIsWhole(static_cast<IOMedia *>(service))"),
        ("service->getLocation()", "apfsRegistryLocation(service)"),
        ("media->getName()", "apfsRegistryName(media)"),
        ("media->getBusyState()", "apfsGetBusyState(media)"),
        ("media->isInactive()", "(apfsGetState(media) & kIOServiceInactiveState)"),
        ("    access  = kIOStorageAccessReader;",
         "    IOLog(\"RAVYN_APFS: dkopen dev=0x%x flags=0x%x\\n\", dev, flags);\n    access  = kIOStorageAccessReader;"),
        ("    return error;\n}",
         "    IOLog(\"RAVYN_APFS: dkopen dev=0x%x error=%d\\n\", dev, error);\n    return error;\n}"),
        ("""static int _IOMedia_is_APFS(IOMedia *media)
{
	IORegistryIterator * iter;
	IORegistryEntry *    entry;
	bool                 apfs = false;

	if ((iter = IORegistryIterator::iterateOver(media, gIOServicePlane, 0))) {
		while ((entry = iter->getNextObject())) {
			if (entry->metaCast("AppleAPFSContainer") != NULL) {
				apfs = true;
				break;
			}
		}
		iter->release();
	}
	return apfs;
}""", """static int _IOMedia_is_APFS(IOMedia *media)
{
	IORegistryIterator * iter;
	IORegistryEntry *    entry;
	bool                 apfs = false;
	const char *         hint = media ? apfsMediaGetContentHint(media) : NULL;

	if (hint && strcmp(hint, "EF57347C-0000-11AA-AA11-00306543ECAC") == 0) {
		return true;
	}
	if (media && (media->metaCast("AppleAPFSMedia") != NULL ||
	              media->metaCast("AppleAPFSVolume") != NULL)) {
		return true;
	}
	if ((iter = IORegistryIterator::iterateOver(media, gIOServicePlane, kIORegistryIterateRecursively))) {
		while ((entry = iter->getNextObject())) {
			if (entry->metaCast("AppleAPFSContainer") != NULL ||
			    entry->metaCast("AppleAPFSContainerScheme") != NULL ||
			    entry->metaCast("AppleAPFSMedia") != NULL ||
			    entry->metaCast("AppleAPFSVolume") != NULL) {
				apfs = true;
				break;
			}
		}
		iter->release();
	}
	return apfs;
}"""),
        ("anchor = whole->getProvider();", "anchor = apfsGetProvider(whole);"),
        ("notifier = anchor->registerInterest(", "notifier = apfsRegisterInterest(anchor,"),
        ("media->setProperty(kIOBSDNameKey,", "apfsSetBSDProperty(media, kIOBSDNameKey,"),
        ("media->setProperty(kIOBSDUnitKey,", "apfsSetBSDProperty(media, kIOBSDUnitKey,"),
        ("media->setProperty(kIOBSDMajorKey,", "apfsSetBSDProperty(media, kIOBSDMajorKey,"),
        ("media->setProperty(kIOBSDMinorKey,", "apfsSetBSDProperty(media, kIOBSDMinorKey,"),
        ("service->getProperty( kIOBSDUnitKey )", "apfsMediaProperty(service, kIOBSDUnitKey)"),
    ):
        assert old in bsd_text, old
        bsd_text = bsd_text.replace(old, new)
    for method, adapter in (
        ("getPreferredBlockSize", "apfsMediaBlockSize"),
        ("getSize", "apfsMediaSize"),
        ("isFormatted", "apfsMediaIsFormatted"),
        ("isWritable", "apfsMediaIsWritable"),
        ("getProperty", "apfsMediaProperty"),
        ("open", "apfsMediaOpen"),
        ("close", "apfsMediaClose"),
        ("read", "apfsMediaRead"),
        ("write", "apfsMediaWrite"),
        ("synchronize", "apfsMediaSynchronize"),
        ("errnoFromReturn", "apfsMediaErrno"),
    ):
        receiver = r"(?P<media>(?:_table\[minorID\]\.|minor->)?media)"
        bsd_text = re.sub(
            receiver + r"->" + method + r"\(\s*(?P<end>\))?",
            lambda match: adapter + "(" + match["media"] + (")" if match["end"] else ", "),
            bsd_text,
        )
    if options.legacy_iokit_data_pointers:
        for old, new in (
            ("    createNodes(media);", """    using CreateNodes = bool (*)(IOMediaBSDClient *, IOMedia *);
    auto create = apfsAuthenticatedIOKitMethod<CreateNodes>(this, 0x888, 0xba52);
    if (create) {
        create(this, media);
    } else {
        createNodes(media);
    }"""),
            ("    registerService();", "    apfsRegisterService(this);"),
            ("    whole = getWholeMedia(media, &slicePathSize);", """    using GetWhole = IOMedia *(*)(IOMediaBSDClient *, IOMedia *, UInt32 *, char *);
    auto getWhole = apfsAuthenticatedIOKitMethod<GetWhole>(this, 0x880, 0x8688);
    whole = getWhole ? getWhole(this, media, &slicePathSize, nullptr)
                     : getWholeMedia(media, &slicePathSize);"""),
            ("    whole = getWholeMedia(media, &slicePathSize, slicePath);",
             """    whole = getWhole ? getWhole(this, media, &slicePathSize, slicePath)
                     : getWholeMedia(media, &slicePathSize, slicePath);"""),
            ("            error = minor->client->ioctl(dev, cmd, data, flags, proc);",
             """            using ClientIoctl = int (*)(IOMediaBSDClient *, dev_t, u_long, caddr_t, int, proc_t);
            auto ioctlMethod = apfsAuthenticatedIOKitMethod<ClientIoctl>(minor->client, 0x890, 0x98a1);
            error = ioctlMethod ? ioctlMethod(minor->client, dev, cmd, data, flags, proc)
                                : minor->client->ioctl(dev, cmd, data, flags, proc);"""),
        ):
            assert bsd_text.count(old) == 1, old
            bsd_text = bsd_text.replace(old, new)
        held = r"(?:_table\[(?:anchorID|minorID)\]\.(?:anchor|media|client)|minor->(?:media|client)|media|client)"
        for method, adapter in (("retain", "apfsObjectRetain"), ("release", "apfsObjectRelease")):
            bsd_text, count = re.subn(
                rf"(?<!\w)({held})->{method}\(\s*\)",
                lambda match: f"{adapter}({match[1]})",
                bsd_text,
            )
            assert count, method
    patched_bsd = OUTPUT / "IOMediaBSDClient.cpp"
    patched_bsd.write_text(bsd_text)
    bsd_obj = OUTPUT / "IOMediaBSDClient.o"
    storage_commands = json.loads((ARM / "logs/iostorage-embedded-commands.json").read_text())
    bsd_flags = next(cmd[:cmd.index("-c")] for cmd in storage_commands
                     if Path(cmd[cmd.index("-c") + 1]).name == bsd_source.name)
    if options.legacy_iokit_data_pointers:
        bsd_flags.append("-DRAVYN_LEGACY_IOKIT_PAC_BRIDGE=1")
    subprocess.run(
        bsd_flags + ["-I", str(HERE), "-c", str(patched_bsd), "-o", str(bsd_obj)],
        check=True,
    )
    storage_dir = bsd_source.parent
    storage_objects = [bsd_obj]
    for filename, substitutions in (
        ("IOMedia.cpp", (
            ("copyClientWithCategory( ( OSSymbol * ) object )",
             "apfsCopyClientWithCategory(this, (OSSymbol *)object)", 3),
            ("copyClientWithCategory((OSSymbol *) object)",
             "apfsCopyClientWithCategory(this, (OSSymbol *)object)", 1),
            ("OSDynamicCast( IOStorage, getProvider( ) )",
             "OSDynamicCast(IOStorage, apfsGetProvider(this))", 2),
            ("provider->open( this,", "apfsMediaOpen(provider, this,", 2),
            ("provider->close( this,", "apfsMediaClose(provider, this,", 1),
            ("setProperty( kIOMediaOpenKey, ", "apfsMediaSetOpen(this, ", 2),
            ("getProvider()->read(this,", "apfsMediaRead(static_cast<IOStorage *>(apfsGetProvider(this)), this,", 1),
            ("getProvider()->write(this,", "apfsMediaWrite(static_cast<IOStorage *>(apfsGetProvider(this)), this,", 1),
            ("return getProvider()->synchronize(this,", "return apfsMediaSynchronize(static_cast<IOStorage *>(apfsGetProvider(this)), this,", 1),
            ("client->getProperty(gIOMatchCategoryKey)", "registryGetProperty(client, gIOMatchCategoryKey, 0x2c8)", 2),
            ("client->getProperty(kIOMediaContentMaskKey)", "registryGetProperty(client, kIOMediaContentMaskKey, 0x2d8)", 1),
            ("driver->getProperty(kIOMediaContentMaskKey)", "registryGetProperty(driver, kIOMediaContentMaskKey, 0x2d8)", 1),
            ("        lockForArbitration();", "        apfsLockArbitration(this);", 1),
            ("        unlockForArbitration();", "        apfsUnlockArbitration(this);", 1),
            ("driver->terminate( )", "apfsTerminate(driver)", 2),
            ("registerService( kIOServiceAsynchronous );", "apfsRegisterService(this, kIOServiceAsynchronous);", 4),
            ("driver->requestProbe( 0 );", "apfsRequestProbe(driver, 0);", 2),
            ("driver->requestProbe(0);", "apfsRequestProbe(driver, 0);", 1),
            ("messageClients(kIOMessageMediaParametersHaveChanged);", "apfsMessageClients(this, kIOMessageMediaParametersHaveChanged);", 1),
            ("getProperty(kIOMediaContentKey)", "apfsMediaProperty(this, kIOMediaContentKey)", 1),
            ("getProperty(kIOMediaContentHintKey)", "apfsMediaProperty(this, kIOMediaContentHintKey)", 1),
            ("setProperty(kIOMediaContentKey, getContentHint());", "setProperty(kIOMediaContentKey, apfsMediaGetContentHint(this));", 1),
        )),
        ("IOStorage.cpp", (
            ("read(client, byteStart, buffer, attributes, &completion);",
             "apfsMediaRead(this, client, byteStart, buffer, attributes, &completion);", 1),
            ("write(client, byteStart, buffer, attributes, &completion);",
             "apfsMediaWrite(this, client, byteStart, buffer, attributes, &completion);", 1),
        )),
        ("IOPartitionScheme.cpp", (
            ("OSDynamicCast( IOStorage, getProvider( ) )",
             "OSDynamicCast(IOStorage, apfsGetProvider(this))", 2),
            ("provider->open( this,", "apfsMediaOpen(provider, this,", 2),
            ("provider->close( this,", "apfsMediaClose(provider, this,", 1),
            ("getProvider( )->read( this,", "apfsMediaRead(static_cast<IOStorage *>(apfsGetProvider(this)), this,", 1),
            ("getProvider( )->write( this,", "apfsMediaWrite(static_cast<IOStorage *>(apfsGetProvider(this)), this,", 1),
            ("return getProvider( )->synchronize( this,", "return apfsMediaSynchronize(static_cast<IOStorage *>(apfsGetProvider(this)), this,", 1),
        )),
    ):
        source = storage_dir / filename
        source_text = source.read_text()
        # Both sources already include the complete IOStorage and IOMedia types here.
        include = "#include <IOKit/storage/IOMedia.h>"
        if include in source_text:
            extra = ""
        elif "#include <IOKit/storage/IOStorage.h>" in source_text:
            include = "#include <IOKit/storage/IOStorage.h>"
            extra = '\n#include <IOKit/storage/IOMedia.h>'
        else:
            include = "#include <IOKit/storage/IOPartitionScheme.h>"
            extra = ""
        assert source_text.count(include) == 1, (filename, include)
        source_text = source_text.replace(
            include, include + extra + '\n#include "apfs-bsd-media-dispatch.h"', 1)
        for old, new, count in substitutions:
            assert source_text.count(old) == count, (filename, old, source_text.count(old))
            source_text = source_text.replace(old, new)
        if options.legacy_iokit_data_pointers and filename == "IOMedia.cpp":
            source_text = "#define RAVYN_LEGACY_IOKIT_PAC_BRIDGE 1\n" + source_text
            old = "compareProperty(table, kIOMedia"
            assert source_text.count(old) == 11
            source_text = source_text.replace(old, "apfsMediaCompareProperty(this, table, kIOMedia")
            source_text, count = re.subn(r"\bdriver->release\(\s*\)", "apfsObjectRelease(driver)", source_text)
            assert count > 0
            source_text, rcount = re.subn(r"\bdriver->retain\(\s*\)", "apfsObjectRetain(driver)", source_text)
            assert rcount > 0
            source_text, count = re.subn(
                r"\bsetProperty\((kIOMedia\w+Key),", r"apfsSetBSDProperty(this, \1,", source_text
            )
            assert count == 15
        patched_source = OUTPUT / filename
        patched_source.write_text(source_text)
        obj = patched_source.with_suffix(".o")
        flags = next(cmd[:cmd.index("-c")] for cmd in storage_commands
                     if Path(cmd[cmd.index("-c") + 1]).name == filename)
        subprocess.run(flags + ["-I", str(HERE), "-c", str(patched_source), "-o", str(obj)], check=True)
        storage_objects.append(obj)

    bsd_archive = OUTPUT / storage_archive.name
    shutil.copyfile(storage_archive, bsd_archive)
    subprocess.run(["llvm-ar", "r", str(bsd_archive), *map(str, storage_objects)], check=True)

container_replacements = {}
if options.legacy_iokit_data_pointers:
    for filename in ("OSArray", "OSSet", "OSOrderedSet", "OSCollection", "OSCollectionIterator", "OSSerialize", "OSSerializeBinary", "OSObject"):
        source = ROOT / "src/ravynos/Kernel/xnu/libkern/c++" / (filename + ".cpp")
        text = '#include "apfs-object-dispatch.h"\n' + source.read_text()
        receiver = '([A-Za-z_][A-Za-z_0-9]*(?:\\[[^\\]\\n]+\\])?(?:(?:\\.|->)[A-Za-z_][A-Za-z_0-9]*(?:\\[[^\\]\\n]+\\])?)*)'
        for method, adapter in [('taggedRetain','apfsTaggedRetain'),('taggedRelease','apfsTaggedRelease')]:
            text = re.sub(receiver + r'->' + method + r'\(', lambda m: adapter+'('+m[1]+', ', text)
        for method, adapter in [('retain','apfsObjectRetain'),('release','apfsObjectRelease')]:
            text = re.sub(receiver + r'->' + method + r'\(\)', lambda m: adapter+'('+m[1]+')', text)
        serialize = {"OSArray": "array[i]", "OSSet": "o", "OSObject": "str"}.get(filename)
        if serialize:
            old = f"{serialize}->serialize(s)"
            assert text.count(old) == 1, old
            text = text.replace(old, f"apfsObjectSerialize({serialize}, s)")
        if filename == "OSSerializeBinary":
            for expr in ("dictValue", "array->array[i - 1]", "set->members->array[i - 1]"):
                old_s = f"{expr}->serialize(this)"
                assert text.count(old_s) == 1, old_s
                text = text.replace(old_s, f"apfsObjectSerialize({expr}, this)")
            assert "o->getMetaClass()" in text
            text = text.replace("o->getMetaClass()", "apfsObjectMetaClass(o)")
        if options.trace_libkern_allocations and filename == "OSArray":
            text = trace_capacity(text, "OSArray")
        if filename == "OSObject":
            for old, new in [
                ("taggedRelease(tag, 1);", """auto method = apfsIOKitMethod<void (*)(const OSObject *, const void *, int)>(this, 0x58);
    if (method) method(this, tag, 1); else taggedRelease(tag, 1);"""),
                ("((OSObject *)object)->retain();", "apfsObjectRetain((OSObject *)object);"),
                ("((OSObject *)object)->release();", "apfsObjectRelease((OSObject *)object);"),
                ("taggedRelease(NULL);", "apfsTaggedRelease(this, NULL);"),
                ("taggedRetain(NULL);", "apfsTaggedRetain(this, NULL);"),
                ("taggedRelease(NULL, when);", """auto method = apfsIOKitMethod<void (*)(const OSObject *, const void *, int)>(this, 0x58);
    if (method) method(this, NULL, when); else taggedRelease(NULL, when);"""),
                ("obj->getMetaClass()", "apfsObjectMetaClass(obj)"),
                ("getMetaClass()->", "apfsObjectMetaClass(this)->"),
                ("meta = getMetaClass();", "meta = apfsObjectMetaClass(this);"),
                ("(const_cast<OSObject *>(this))->free();", """OSObject *object = const_cast<OSObject *>(this);
        auto method = apfsObjectFreeMethod(object);
        if (method) method(object); else object->free();"""),
                ("delete this;", """auto destructor = apfsIOKitMethod<void (*)(OSObject *)>(this, 0x8);
    if (destructor) destructor(this); else delete this;"""),
            ]:
                assert old in text, old
                text = text.replace(old, new)
        patched = OUTPUT / (filename + ".cpp")
        patched.write_text(text)
        obj = OUTPUT / (filename + ".cpo")
        subprocess.run(service_flags + shlex.split(config_defines)
            + ["-I", str(XNU / "libkern/DEVELOPMENT"), "-I", str(source.parent),
               "-I", str(ROOT / "src/ravynos/Kernel/xnu/EXTERNAL_HEADERS"), "-I", str(HERE),
               *(["-DRAVYN_ES_PROVIDER=1"] if options.endpointsecurity else []), "-Wno-everything",
               "-c", str(patched), "-o", str(obj)], check=True)
        container_replacements[str(XNU / "libkern/DEVELOPMENT" / (filename + ".cpo"))] = str(obj)

if options.legacy_iokit_data_pointers:
    source = ROOT / "src/ravynos/Kernel/xnu/libkern/c++/OSMetaClass.cpp"
    text = '#include "apfs-object-dispatch.h"\n' + source.read_text()
    text = text.replace("result = meta->alloc();", "result = apfsMetaAlloc(meta);")
    text = text.replace("check->getMetaClass()", "apfsObjectMetaClass(check)")
    patched = OUTPUT / "OSMetaClass.cpp"
    patched.write_text(text)
    obj = OUTPUT / "OSMetaClass.cpo"
    canonical = XNU / "libkern/DEVELOPMENT"
    definitions = next(line.split("=",1)[1] for line in (canonical / "Makefile").read_text().splitlines() if line.startswith("export CONFIG_DEFINES ="))
    subprocess.run(service_flags + shlex.split(definitions)
        + ["-I", str(canonical), "-include", str(canonical / "meta_features.h"),
           "-I", str(source.parent), "-I", str(ROOT / "src/ravynos/Kernel/xnu/EXTERNAL_HEADERS"),
           "-I", str(HERE), *(["-DRAVYN_ES_PROVIDER=1"] if options.endpointsecurity else []),
           "-Wno-everything", "-c", str(patched), "-o", str(obj)], check=True)
    container_replacements[str(canonical / "OSMetaClass.cpo")] = str(obj)
    rt_source = ROOT / "src/ravynos/Kernel/xnu/libkern/libclosure/runtime.cpp"
    rt_text = rt_source.read_text()
    rt_helpers = "\n".join([
        "#include <kern/debug.h>",
        "template <typename Fn>",
        "static Fn rvn_block_auth_fn(Fn const *slot) {",
        "    uintptr_t raw = reinterpret_cast<uintptr_t>(*slot);",
        "    uintptr_t stripped = raw;",
        r'    __asm__ volatile(".arch_extension pauth\n\txpaci %0" : "+r"(stripped));',
        "    if (stripped == raw) return *slot;",
        "    uintptr_t authed = raw;",
        "    const uintptr_t mod = reinterpret_cast<uintptr_t>(slot);",
        r'    __asm__ volatile(".arch_extension pauth\n\tautia %0, %1" : "+r"(authed) : "r"(mod));',
        "    if (authed != stripped) panic(\"Block PAC auth failed at slot %p (raw %p)\", slot, (void *)raw);",
        "    return reinterpret_cast<Fn>(authed);",
        "}",
        "template <typename Fn>",
        "static Fn rvn_block_resign_fn(Fn const *src_slot, Fn const *dst_slot) {",
        "    uintptr_t raw = reinterpret_cast<uintptr_t>(*src_slot);",
        "    uintptr_t stripped = raw;",
        r'    __asm__ volatile(".arch_extension pauth\n\txpaci %0" : "+r"(stripped));',
        "    if (stripped == raw) return *src_slot;",
        "    uintptr_t authed = raw;",
        "    const uintptr_t src_mod = reinterpret_cast<uintptr_t>(src_slot);",
        r'    __asm__ volatile(".arch_extension pauth\n\tautia %0, %1" : "+r"(authed) : "r"(src_mod));',
        "    if (authed != stripped) panic(\"Block resign PAC auth failed at slot %p (raw %p)\", src_slot, (void *)raw);",
        "    const uintptr_t dst_mod = reinterpret_cast<uintptr_t>(dst_slot);",
        r'    __asm__ volatile(".arch_extension pauth\n\tpacia %0, %1" : "+r"(authed) : "r"(dst_mod));',
        "    return reinterpret_cast<Fn>(authed);",
        "}",
    ])
    rt_inc = "static void\n_Block_call_copy_helper(void *result, struct Block_layout *aBlock)"
    assert rt_text.count(rt_inc) == 1, rt_inc
    rt_text = rt_text.replace(rt_inc, rt_helpers + "\n" + rt_inc, 1)
    for r_old, r_new in (
        ("(*desc->copy)(result, aBlock);", "(*rvn_block_auth_fn(&desc->copy))(result, aBlock);"),
        ("(*desc->dispose)(aBlock);", "(*rvn_block_auth_fn(&desc->dispose))(aBlock);"),
        ("#if __has_feature(ptrauth_calls)\n\t\t// Resign the invoke pointer as it uses address authentication.\n\t\tresult->invoke = aBlock->invoke;\n#endif",
         "result->invoke = rvn_block_resign_fn(&aBlock->invoke, &result->invoke);"),
        ("copy2->byref_keep = src2->byref_keep;", "copy2->byref_keep = rvn_block_resign_fn(&src2->byref_keep, &copy2->byref_keep);"),
        ("copy2->byref_destroy = src2->byref_destroy;", "copy2->byref_destroy = rvn_block_resign_fn(&src2->byref_destroy, &copy2->byref_destroy);"),
        ("(*src2->byref_keep)(copy, src);", "(*rvn_block_auth_fn(&src2->byref_keep))(copy, src);"),
        ("(*byref2->byref_destroy)(byref);", "(*rvn_block_auth_fn(&byref2->byref_destroy))(byref);"),
    ):
        assert rt_text.count(r_old) == 1, r_old
        rt_text = rt_text.replace(r_old, r_new, 1)
    rt_patched = OUTPUT / "libclosure-runtime.cpp"
    rt_patched.write_text(rt_text)
    rt_obj = OUTPUT / "libclosure-runtime.cpo"
    subprocess.run(service_flags + shlex.split(definitions)
        + ["-I", str(canonical), "-include", str(canonical / "meta_features.h"),
           "-I", str(rt_source.parent),
           "-I", str(ROOT / "src/ravynos/Kernel/xnu/EXTERNAL_HEADERS"), "-Wno-everything",
           "-c", str(rt_patched), "-o", str(rt_obj)], check=True)
    container_replacements[str(canonical / "runtime.cpo")] = str(rt_obj)

if options.legacy_iokit_data_pointers:
    source = ROOT / "src/ravynos/Kernel/xnu/iokit/Kernel/IOCPU.cpp"
    text = '#include <IOKit/IOService.h>\n#include "apfs-registry-dispatch.h"\n' + source.read_text()
    for key in ("key", "gIOInterruptControllersKey", "gIOInterruptSpecifiersKey"):
        old = "service->getProperty(" + key + ")"
        assert text.count(old) == 1
        text = text.replace(old, "registryGetProperty(service, " + key + ", 0x2c8)")
    patched = OUTPUT / "IOCPU.cpp"
    patched.write_text(text)
    obj = OUTPUT / "IOCPU.cpo"
    subprocess.run(service_flags + shlex.split(config_defines)
        + ["-I", str(service_config), "-include", str(service_config / "meta_features.h"),
           "-I", str(source.parent), "-I", str(ROOT / "src/ravynos/Kernel/xnu/EXTERNAL_HEADERS"),
           "-I", str(HERE), *(["-DRAVYN_ES_PROVIDER=1"] if options.endpointsecurity else []),
           "-Wno-everything", "-c", str(patched), "-o", str(obj)], check=True)
    container_replacements[str(XNU / "iokit/DEVELOPMENT/IOCPU.cpo")] = str(obj)

if options.legacy_iokit_data_pointers:
    source = ROOT / "src/ravynos/Kernel/xnu/iokit/Kernel/IOCatalogue.cpp"
    text = '#include "apfs-object-dispatch.h"\n' + source.read_text()
    assert text.count("service->getMetaClass()") == 2
    text = text.replace("service->getMetaClass()", "apfsObjectMetaClass(service)")
    patched = OUTPUT / "IOCatalogue.cpp"
    patched.write_text(text)
    obj = OUTPUT / "IOCatalogue.cpo"
    subprocess.run(service_flags + shlex.split(config_defines)
        + ["-I", str(service_config), "-include", str(service_config / "meta_features.h"),
           "-I", str(source.parent), "-I", str(ROOT / "src/ravynos/Kernel/xnu/EXTERNAL_HEADERS"),
           "-I", str(HERE), *(["-DRAVYN_ES_PROVIDER=1"] if options.endpointsecurity else []),
           "-Wno-everything", "-c", str(patched), "-o", str(obj)], check=True)
    container_replacements[str(XNU / "iokit/DEVELOPMENT/IOCatalogue.cpo")] = str(obj)

# Build the real ES provider adapters and all newly wired host MAC dispatch sites.
es_objects = []
es_replacements = {}
# These source hooks also affect VFS reclamation without the optional donor.
# Always link their matching dispatch implementations into newly built candidates.
for relative, original in (
    ("security/mac_base.c", XNU / "security/DEVELOPMENT/mac_base.o"),
    ("security/mac_file.c", XNU / "security/DEVELOPMENT/mac_file.o"),
    ("security/mac_process.c", XNU / "security/DEVELOPMENT/mac_process.o"),
    ("security/mac_vfs.c", XNU / "security/DEVELOPMENT/mac_vfs.o"),
    ("bsd/kern/kern_cs.c", XNU / "bsd/DEVELOPMENT/kern_cs.o"),
    ("bsd/kern/kern_descrip.c", XNU / "bsd/DEVELOPMENT/kern_descrip.o"),
    ("osfmk/kern/thread.c", XNU / "osfmk/DEVELOPMENT/thread.o"),
):
    source = ROOT / "src/ravynos/Kernel/xnu" / relative
    if relative == "security/mac_file.c":
        mf_text = source.read_text()
        mf_anchor = "\tMAC_CHECK(file_check_library_validation, proc, fg, slice_offset, error_message, error_message_size);"
        mf_repl = (
            "\textern int csr_check(uint32_t);\n"
            "\tif (csr_check(0x2 /* CSR_ALLOW_UNRESTRICTED_FS */) == 0) return 0;\n"
            + mf_anchor
        )
        assert mf_text.count(mf_anchor) == 1, "mac_file_check_library_validation anchor not found"
        mf_text = mf_text.replace(mf_anchor, mf_repl, 1)
        mm_anchor = "\t*maxprot = maxp;\n\treturn error;"
        mm_repl = (
            "\t*maxprot = maxp;\n"
            "\t{ extern int csr_check(uint32_t);\n"
            "\t  if (error == EPERM && (prot & 4) && csr_check(0x2) == 0) return 0; }\n"
            "\treturn error;"
        )
        assert mf_text.count(mm_anchor) == 1, "mac_file_check_mmap anchor not found"
        mf_text = mf_text.replace(mm_anchor, mm_repl, 1)
        mf_patched = OUTPUT / "mac_file.c"
        mf_patched.write_text(mf_text)
        source = mf_patched
    elif relative == "security/mac_vfs.c":
        mv_text = source.read_text()
        mv_anchor = "\tVFS_KERNEL_DEBUG_END1(43, vp);"
        mv_repl = (
            mv_anchor + "\n"
            "\t{ extern int csr_check(uint32_t);\n"
            "\t  if (error != 0 && cs_flags && (*cs_flags & 0x00000002u /* CS_ADHOC */) && csr_check(0x2) == 0) {\n"
            "\t      *cs_flags |= 0x00000001u /* CS_VALID */;\n"
            "\t      error = 0;\n"
            "\t      fatal_failure_desc_len = 0;\n"
            "\t  }\n"
            "\t}"
        )
        assert mv_text.count(mv_anchor) == 1, "mac_vnode_check_signature anchor not found"
        mv_patched = OUTPUT / "mac_vfs.c"
        mv_patched.write_text(mv_text.replace(mv_anchor, mv_repl, 1))
        source = mv_patched
    obj = OUTPUT / (Path(relative).stem + "-es.o")
    flags = [str(source) if x == str(patched_src) else
             str(obj) if x == str(patched_obj) else x for x in rootless_cmd]
    cwd = XNU / "bsd/DEVELOPMENT"
    if relative == "osfmk/kern/thread.c":
        flags = shlex.split((NATIVE / "startup-donor-check-compile.txt").read_text())
        candidates = [i for i, x in enumerate(flags) if x.endswith(".c") and not x.startswith("-")]
        assert len(candidates) == 1
        flags[candidates[0]] = str(source)
        flags[flags.index("-o") + 1] = str(obj)
        if "-MF" in flags: flags[flags.index("-MF") + 1] = str(OUTPUT / "thread-es.d")
        cwd = XNU / "osfmk/DEVELOPMENT"
    subprocess.run(flags, cwd=cwd, check=True)
    es_replacements[str(original)] = str(obj)
if options.endpointsecurity:
    es_build = ARM / "build/endpointsecurity-01"
    es_c = OUTPUT / "endpointsecurity-bridge.o"
    flags = [str(HERE / "endpointsecurity-bridge.c") if x == str(patched_src) else
             str(es_c) if x == str(patched_obj) else x for x in rootless_cmd]
    subprocess.run(flags + ["-I", str(NATIVE)], cwd=XNU / "bsd/DEVELOPMENT", check=True)
    es_cpp = OUTPUT / "endpointsecurity-iokit.o"
    subprocess.run(registry_flags + ["-I", str(NATIVE), "-Wno-everything",
        "-c", str(HERE / "endpointsecurity-iokit.cpp"), "-o", str(es_cpp)], check=True)
    es_kernel_obj = es_build / "endpointsecurity-kernel.o"
    if options.legacy_iokit_data_pointers:
        import struct as _struct
        es_asm_src = es_build / "endpointsecurity-kernel.S"
        es_out_lines = []
        in_text = False
        pac_pairs = set()
        patched_calls = 0
        inc_re = re.compile(r'^\.incbin\s+"([^"]+)",\s*(\d+),\s*(\d+)\s*$')
        file_cache = {}
        for line in es_asm_src.read_text().splitlines():
            s = line.strip()
            if s.startswith(".section "):
                in_text = ("__TEXT,__text" in s) or ("__TEXT_EXEC,__text" in s)
            m = inc_re.match(s) if in_text else None
            if not m:
                es_out_lines.append(line)
                continue
            fpath, foff, flen = m.group(1), int(m.group(2)), int(m.group(3))
            if fpath not in file_cache:
                file_cache[fpath] = Path(fpath).read_bytes()
            buf = file_cache[fpath][foff:foff + flen]
            cur = 0
            for idx in range(0, flen, 4):
                (word,) = _struct.unpack_from("<I", buf, idx)
                is_blraa = (word & 0xfffffc00) == 0xd73f0800
                is_braa = (word & 0xfffffc00) == 0xd71f0800
                if is_blraa or is_braa:
                    if idx > cur:
                        es_out_lines.append(f'.incbin "{fpath}", {foff + cur}, {idx - cur}')
                    rn = (word >> 5) & 31
                    rm = word & 31
                    pac_pairs.add((rn, rm))
                    op = "bl" if is_blraa else "b"
                    es_out_lines.append(f"{op} _rvn_es_pac_call_x{rn}_x{rm}")
                    patched_calls += 1
                    cur = idx + 4
            if cur < flen:
                es_out_lines.append(f'.incbin "{fpath}", {foff + cur}, {flen - cur}')
        assert patched_calls > 0, "No ES blraa/braa calls patched"
        es_out_lines.append(".section __TEXT,__text,regular,pure_instructions")
        es_out_lines.append(".p2align 2")
        for rn, rm in sorted(pac_pairs):
            tmp = next(r for r in (17, 16, 15, 14, 13) if r not in (rn, rm))
            lbl = f"_rvn_es_pac_call_x{rn}_x{rm}"
            es_out_lines.extend([
                f".globl {lbl}",
                f"{lbl}:",
                f"    mov x{tmp}, x{rn}",
                f"    xpaci x{tmp}",
                f"    cmp x{tmp}, x{rn}",
                "    b.ne 1f",
                f"    br x{rn}",
                "1:",
                f"    braa x{rn}, x{rm}",
            ])
        es_asm_out = OUTPUT / "endpointsecurity-kernel-pac.S"
        es_asm_out.write_text(chr(10).join(es_out_lines) + chr(10))
        es_kernel_obj = OUTPUT / "endpointsecurity-kernel-pac.o"
        subprocess.run(
            ["/usr/bin/clang", "-target", "aarch64-apple-darwin19.6", "-march=armv8.3-a",
             "-c", str(es_asm_out), "-o", str(es_kernel_obj)],
            check=True,
        )
        print(f"EndpointSecurity PAC ABI: wrapped {patched_calls} blraa/braa calls across {len(pac_pairs)} register pairs")
    es_objects = [es_c, es_cpp, es_kernel_obj, es_build / "constructors.o"]
    startup_source = NATIVE / "startup-donor-check.c"
    startup_text = startup_source.read_text()
    marker = "#if CONFIG_MACF\n\tmac_policy_initmach();"
    insert = """#if CONFIG_MACF
    int es_enabled = 1;
    PE_parse_boot_argn("ravyn_es", &es_enabled, sizeof(es_enabled));
    if (es_enabled) {
        extern int ravyn_native_endpointsecurity_init(void);
        int es_result = ravyn_native_endpointsecurity_init();
        printf("RAVYN_ES: startup returned=0x%x\\n", es_result);
        if (es_result) panic("EndpointSecurity provider startup failed: 0x%x", es_result);
    }
\tmac_policy_initmach();"""
    if options.installed_native_policies:
        insert = insert.replace("#if CONFIG_MACF", """#if CONFIG_MACF
    extern int ravyn_native_apfs_init(void);
    int apfs_result = ravyn_native_apfs_init();
    printf("RAVYN_INSTALLED_APFS: startup returned=%d\\n", apfs_result);
    if (apfs_result) panic("Installed APFS initialization failed: %d", apfs_result);""", 1)
    assert startup_text.count(marker) == 1
    startup_patched = OUTPUT / "startup-endpointsecurity.c"
    startup_patched.write_text(startup_text.replace(marker, insert))
    startup_obj = OUTPUT / "startup-endpointsecurity.o"
    flags = shlex.split((NATIVE / "startup-donor-check-compile.txt").read_text())
    candidates = [i for i, x in enumerate(flags) if x.endswith(".c") and not x.startswith("-")]
    assert len(candidates) == 1
    flags[candidates[0]] = str(startup_patched)
    flags[flags.index("-o") + 1] = str(startup_obj)
    if "-MF" in flags: flags[flags.index("-MF") + 1] = str(OUTPUT / "startup-es.d")
    subprocess.run(flags, cwd=XNU / "osfmk/DEVELOPMENT", check=True)
    es_replacements[str(NATIVE / "startup-donor-check.o")] = str(startup_obj)

print("Step 3: Link kernel candidate with APFS...")
command = shlex.split(json.loads((NATIVE / (STEM + ".json")).read_text())["command"])
if options.installed_native_policies:
    import importlib.util
    spec = importlib.util.spec_from_file_location("installed_policy_support", HERE / "installed-policy-support.py")
    support = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(support)
    policy_replacements = support.build(ROOT, OUTPUT, rootless_cmd, patched_src, patched_obj)
    for original, replacement in policy_replacements.items():
        assert command.count(original) == 1, original
        command[command.index(original)] = replacement
    sbx_spec = importlib.util.spec_from_file_location("installed_sandbox_abi", HERE / "installed-sandbox-abi.py")
    sbx_abi = importlib.util.module_from_spec(sbx_spec)
    sbx_spec.loader.exec_module(sbx_abi)
    sbx_replacements, sbx_extra_objects = sbx_abi.build(ROOT, OUTPUT)
    for original, replacement in sbx_replacements.items():
        assert command.count(original) == 1, original
        command[command.index(original)] = replacement
    for obj in sbx_extra_objects:
        command.insert(-2, obj)

# Replace libiosurface (with candidate-local IOMFB swap pacing to prevent cpus=1 starvation)
iomfb_src = (ARM / "tools/iomobile-framebuffer-arm64.cpp").read_text()
iomfb_target = "    IOLockUnlock(lock);\n    return ret;\n}\n\nIOReturn IOMobileFramebuffer::newUserClient"
iomfb_repl = "    IOLockUnlock(lock);\n    if (selector == 5 && ret == kIOReturnSuccess)\n        IOSleep(50);\n    return ret;\n}\n\nIOReturn IOMobileFramebuffer::newUserClient"
assert iomfb_target in iomfb_src
iomfb_pwr_old = "void IOMobileFramebuffer::setPowered(bool value, const ScanoutLayer layers[3], uint32_t background)\n{\n    IOLockLock(frameLock);"
iomfb_pwr_new = "void IOMobileFramebuffer::setPowered(bool value, const ScanoutLayer layers[3], uint32_t background)\n{\n    IOLog(\"RAVYN-IOMFB setPowered=%d\\n\", value ? 1 : 0);\n    IOLockLock(frameLock);"
assert iomfb_pwr_old in iomfb_src
iomfb_local_cpp = OUTPUT / "iomobile-framebuffer-arm64.cpp"
iomfb_src = iomfb_src.replace(iomfb_target, iomfb_repl, 1).replace(iomfb_pwr_old, iomfb_pwr_new, 1)
if options.trace_iomfb_content:
    present = """    if (copied)
        draw(layers, background);
    IOLockUnlock(frameLock);"""
    traced_present = r"""    if (copied) {
        draw(layers, background);
        static uint32_t reportSequence;
        const uint32_t frame = __atomic_add_fetch(&reportSequence, 1, __ATOMIC_RELAXED);
        static uint32_t firstNonBlackLogged;
        uint32_t probeOutput = 0;
        if (!__atomic_load_n(&firstNonBlackLogged, __ATOMIC_RELAXED)) {
            for (unsigned y = 1; y < 8; ++y) {
                const auto row = reinterpret_cast<const uint32_t *>(
                    pixels + uint64_t(height * y / 8) * pitch);
                for (unsigned x = 1; x < 8; ++x)
                    probeOutput |= row[width * x / 8];
            }
        }
        const bool newlyNonBlack = (probeOutput & 0x00ffffffU) != 0 &&
            __atomic_exchange_n(&firstNonBlackLogged, 1, __ATOMIC_RELAXED) == 0;
        if (frame <= 4 || (frame % 128) == 0 || newlyNonBlack) {
            uint32_t input[3] = {};
            uint32_t output = 0;
            for (unsigned i = 0; i < 3; ++i) {
                const auto &layer = layers[i];
                if (!layer.surface.object)
                    continue;
                for (unsigned y = 1; y < 8; ++y) {
                    const unsigned sy = layer.source.y + uint64_t(layer.source.height) * y / 8;
                    const auto row = reinterpret_cast<const uint32_t *>(
                        layer.surface.bytes + uint64_t(sy) * layer.surface.pitch);
                    for (unsigned x = 1; x < 8; ++x) {
                        const unsigned sx = layer.source.x + uint64_t(layer.source.width) * x / 8;
                        input[i] |= row[sx];
                    }
                }
            }
            for (unsigned y = 1; y < 16; ++y) {
                const auto row = reinterpret_cast<const uint32_t *>(
                    pixels + uint64_t(height * y / 16) * pitch);
                for (unsigned x = 1; x < 16; ++x)
                    output |= row[width * x / 16];
            }
            IOLog("RAVYN-IOMFB frame=%u ids=%u,%u,%u sampleBGRA=%08x,%08x,%08x scanout=%08x\n",
                  frame, layers[0].surface.id, layers[1].surface.id, layers[2].surface.id,
                  input[0], input[1], input[2], output);
        }
    }
    IOLockUnlock(frameLock);"""
    assert iomfb_src.count(present) == 1
    iomfb_src = iomfb_src.replace(present, traced_present, 1)
if options.standard_userclient_names:
    assert "IOMobileFramebufferRavynUserClient" in iomfb_src
    iomfb_src = iomfb_src.replace("IOMobileFramebufferRavynUserClient", "IOMobileFramebufferUserClient")
if options.fix_iomfb_swap_wait:
    old_early_1 = """    if ((updates | disabled) & ~0x80000007U)
        return kIOReturnUnsupported;"""
    new_early_1 = """    if ((updates | disabled) & ~0x80000007U) {
        completedPollTickets[ticket % completionSlots] = ticket;
        IOLog("RAVYN-IOMFB rejected swap early ticket=%u updates=%#x disabled=%#x\\n",
              ticket, updates, disabled);
        return kIOReturnUnsupported;
    }"""
    assert iomfb_src.count(old_early_1) == 1, "old_early_1"
    iomfb_src = iomfb_src.replace(old_early_1, new_early_1, 1)

    old_early_2 = """        if (updates != 1 || disabled != 1 || !input[0x54 / 4])
            return kIOReturnBadArgument;"""
    new_early_2 = """        if (updates != 1 || disabled != 1 || !input[0x54 / 4]) {
            completedPollTickets[ticket % completionSlots] = ticket;
            IOLog("RAVYN-IOMFB rejected idle replay ticket=%u updates=%#x disabled=%#x id=%u\\n",
                  ticket, updates, disabled, input[0x54 / 4]);
            return kIOReturnBadArgument;
        }"""
    assert iomfb_src.count(old_early_2) == 1, "old_early_2"
    iomfb_src = iomfb_src.replace(old_early_2, new_early_2, 1)

    old_present = """        if (display->present(layers, background)) {
            completedTicket = ticket;
            completedPollTickets[ticket % completionSlots] = ticket;
        }"""
    new_present = """        if (display->present(layers, background)) {
            completedTicket = ticket;
            completedPollTickets[ticket % completionSlots] = 0;
        } else {
            completedPollTickets[ticket % completionSlots] = ticket;
        }"""
    assert iomfb_src.count(old_present) == 1, "old_present"
    iomfb_src = iomfb_src.replace(old_present, new_present, 1)

    old_rej = """    } else {
        static unsigned rejected;"""
    new_rej = """    } else {
        completedPollTickets[ticket % completionSlots] = ticket;
        static unsigned rejected;"""
    assert iomfb_src.count(old_rej) == 1, "old_rej"
    iomfb_src = iomfb_src.replace(old_rej, new_rej, 1)

    old_sel6 = """    if (selector == 6) {
        const uint64_t requested = args->scalarInput[0];
        const uint64_t mode = args->scalarInput[1];
        if (!requested || requested > UINT32_MAX)
            return kIOReturnBadArgument;
        if (args->scalarInput[2] != 0)
            return kIOReturnUnsupported;
        // QuartzCore polls in-flight slots with either high-bit mode.
        // Keep exact recent copies so a newer frame cannot complete a gap.
        if (mode == 0x80000000U || mode == 0x80000001U)
            return completedPollTickets[requested % completionSlots] == requested ?
                kIOReturnSuccess : kIOReturnNotReady;
        if (mode == 1)
            return requested == completedTicket ? kIOReturnSuccess : kIOReturnNotReady;
        return kIOReturnUnsupported;
    }"""
    new_sel6 = """    if (selector == 6) {
        const uint64_t requested = args->scalarInput[0];
        const uint64_t mode = args->scalarInput[1];
        if (!requested || requested > UINT32_MAX)
            return kIOReturnBadArgument;
        if (mode != 0 && mode != 1 && mode != 0x80000000U && mode != 0x80000001U)
            return kIOReturnUnsupported;
        // Swaps present synchronously in selector 5; any ticket <= completedTicket
        // (modulo 32-bit wrap) remains completed even after >16 idle-replay swaps,
        // unless explicitly recorded in completedPollTickets as a failed/unpresented gap.
        const uint32_t req32 = static_cast<uint32_t>(requested);
        bool done = completedTicket != 0 &&
            (uint32_t(completedTicket - req32) < 0x80000000U);
        if (done) {
            for (uint32_t failed : completedPollTickets) {
                if (failed == req32) {
                    done = false;
                    break;
                }
            }
        }
        if (done)
            return kIOReturnSuccess;
        static unsigned pendingLogs;
        if (__atomic_fetch_add(&pendingLogs, 1, __ATOMIC_RELAXED) < 16)
            IOLog("RAVYN-IOMFB swap_wait pending req=%u completed=%u ticket=%u swapping=%d mode=%#llx timeout=%llu\\n",
                  req32, completedTicket, ticket, swapping ? 1 : 0, mode, args->scalarInput[2]);
        return (mode & 0x80000000U) ? kIOReturnBusy : kIOReturnNotReady;
    }"""
    assert iomfb_src.count(old_sel6) == 1, "old_sel6"
    iomfb_src = iomfb_src.replace(old_sel6, new_sel6, 1)

iomfb_local_cpp.write_text(iomfb_src)
iomfb_flags = json.loads((ARM / "logs/iohid-embedded-commands.json").read_text())[0]
iomfb_base_flags = iomfb_flags[:iomfb_flags.index("-c")] + ["-I", str(ARM / "tools")]
iomfb_flags = iomfb_base_flags + ["-DRAVYN_RECOVERY_POINTER=1", "-DRAVYN_RECOVERY_SWAP_TRACE=1"]
iomfb_local_o = OUTPUT / "iomobile-framebuffer-arm64.o"
subprocess.run([*iomfb_flags, "-c", str(iomfb_local_cpp), "-o", str(iomfb_local_o)], check=True)
# Candidate-local iosurface-arm64.o (Candidate 206: selector 10 getValue, CreationProperties,
# SurfaceState.maxPropertySize, multi-plane IOSurfacePlaneInfo, sel 8/20/21/23/25/29, global lookup).
import iosurface_patch_206 as _iosurf_206
iosurf_src = _iosurf_206.patch_iosurface_source((ARM / "tools/iosurface-arm64.cpp").read_text())
if options.iosurface_144m:
    # Boot 178 observed valid 6016-wide BGRA requests with 144 MiB backing.
    # Keep the per-client budget and geometry checks in effect.
    old_surface_limit = "static constexpr uint32_t maxSurfaceBytes = 128 * 1024 * 1024;"
    new_surface_limit = "static constexpr uint32_t maxSurfaceBytes = 144 * 1024 * 1024;"
    assert iosurf_src.count(old_surface_limit) == 1
    iosurf_src = iosurf_src.replace(old_surface_limit, new_surface_limit, 1)
    old_client_limit = "static constexpr uint64_t maxClientBytes = 256 * 1024 * 1024;"
    new_client_limit = "static constexpr uint64_t maxClientBytes = 512 * 1024 * 1024;"
    assert iosurf_src.count(old_client_limit) == 1
    iosurf_src = iosurf_src.replace(old_client_limit, new_client_limit, 1)
if options.trace_iosurface_allocation:
    iosurf_src = _iosurf_206.add_allocation_diagnostics(iosurf_src)
iosurf_local_cpp = OUTPUT / "iosurface-arm64.cpp"
if options.standard_userclient_names:
    assert "IOSurfaceRavynUserClient" in iosurf_src
    iosurf_src = iosurf_src.replace("IOSurfaceRavynUserClient", "IOSurfaceRootUserClient")
    old_sel34 = "        } else {\n            ret = insert(port->surface, result);\n        }\n        object->release();"
    new_sel34 = (
        "        } else {\n"
        "            ret = insert(port->surface, result);\n"
        "            static unsigned lookupPortLogs;\n"
        "            if (ret == kIOReturnSuccess && __atomic_fetch_add(&lookupPortLogs, 1, __ATOMIC_RELAXED) < 12)\n"
        "                IOLog(\"RAVYN-IOSURFACE lookup-port id=%u %ux%u planes=%u\\n\",\n"
        "                      result->id, result->width, result->height, result->planeCount);\n"
        "        }\n"
        "        object->release();"
    )
    assert iosurf_src.count(old_sel34) == 1, "sel 34 insert block not found"
    iosurf_src = iosurf_src.replace(old_sel34, new_sel34, 1)
iosurf_local_cpp.write_text(iosurf_src)
local_iosurf_o = OUTPUT / "iosurface-arm64.o"
subprocess.run([*iomfb_base_flags, "-c", str(iosurf_local_cpp), "-o", str(local_iosurf_o)], check=True)
local_pl050_o = OUTPUT / "recovery-pl050-mouse.o"
local_pl050_o.write_bytes(subprocess.check_output(["llvm-ar", "p", str(ARCHIVE), "recovery-pl050-mouse.o"]))
local_iosurf_a = OUTPUT / "libiosurface-with-pl050.a"
if local_iosurf_a.exists():
    local_iosurf_a.unlink()
subprocess.run(["llvm-ar", "rcs", str(local_iosurf_a), str(local_iosurf_o), str(iomfb_local_o), str(local_pl050_o)], check=True)
command[command.index(f"-Wl,-force_load,{SOURCE}")] = f"-Wl,-force_load,{local_iosurf_a}"
if options.adapt_probe:
    command[command.index(f"-Wl,-force_load,{storage_archive}")] = f"-Wl,-force_load,{bsd_archive}"

# Boot 179 reached IOKit's independent ARM pageable mapping maximum.
# Keep the usual 96 MiB segment size. IOIteratePageableMaps grows an
# individual segment to the requested size when the existing maps are full.
iokit_pageable_obj = None
if options.iokit_pageable_144m:
    iolib_source = registry_source.with_name("IOLib.cpp")
    iolib_text = iolib_source.read_text()
    old_limit = "enum { kIOPageableMaxMapSize = 96 * 1024 * 1024 };"
    new_limit = "enum { kIOPageableMaxMapSize = 144 * 1024 * 1024 };"
    assert iolib_text.count(old_limit) == 1
    patched_iolib = OUTPUT / "IOLib.cpp"
    iolib_text = iolib_text.replace(old_limit, new_limit, 1)
    assert iolib_text.count("#include <sys/msgbuf.h>") == 1
    patched_iolib.write_text(iolib_text.replace("#include <sys/msgbuf.h>",
                                                 "#include <sys/msgbuf.h>\n#include <sys/proc.h>", 1))
    iokit_pageable_obj = OUTPUT / "IOLib.cpo"
    # Preserve the original DEVELOPMENT IOKit accounting and tracing.
    subprocess.run(
        [*iomfb_base_flags, "-I", str(iolib_source.parent), "-DDEVELOPMENT=1",
         "-DIOKITSTATS=1", "-DIOTRACKING=1", "-DIOALLOCDEBUG=1",
         "-c", str(patched_iolib), "-o", str(iokit_pageable_obj)],
        check=True,
    )

# Insert libapfs_kernel.a
apfs_lib_for_link = APFS_LIB
if options.legacy_iokit_data_pointers:
    import struct as _apfs_struct
    apfs_asm_src = library_directory / "apfs-kernel.S"
    assert apfs_asm_src.exists(), apfs_asm_src
    apfs_out_lines = []
    apfs_in_text = False
    apfs_pac_pairs = set()
    apfs_patched_calls = 0
    apfs_inc_re = re.compile(r'^\.incbin\s+"([^"]+)",\s*(\d+),\s*(\d+)\s*$')
    apfs_file_cache = {}
    for line in apfs_asm_src.read_text().splitlines():
        s = line.strip()
        if s.startswith(".section "):
            apfs_in_text = ("__TEXT,__text" in s) or ("__TEXT_EXEC,__text" in s)
        m = apfs_inc_re.match(s) if apfs_in_text else None
        if not m:
            apfs_out_lines.append(line)
            continue
        fpath, foff, flen = m.group(1), int(m.group(2)), int(m.group(3))
        if fpath not in apfs_file_cache:
            apfs_file_cache[fpath] = Path(fpath).read_bytes()
        buf = apfs_file_cache[fpath][foff:foff + flen]
        cur = 0
        for idx in range(0, flen, 4):
            (word,) = _apfs_struct.unpack_from("<I", buf, idx)
            is_blraa = (word & 0xfffffc00) == 0xd73f0800
            is_braa = (word & 0xfffffc00) == 0xd71f0800
            if is_blraa or is_braa:
                if idx > cur:
                    apfs_out_lines.append(f'.incbin "{fpath}", {foff + cur}, {idx - cur}')
                rn = (word >> 5) & 31
                rm = word & 31
                apfs_pac_pairs.add((rn, rm))
                op = "bl" if is_blraa else "b"
                apfs_out_lines.append(f"{op} _rvn_apfs_pac_call_x{rn}_x{rm}")
                apfs_patched_calls += 1
                cur = idx + 4
        if cur < flen:
            apfs_out_lines.append(f'.incbin "{fpath}", {foff + cur}, {flen - cur}')
    assert apfs_patched_calls > 0, "No APFS blraa/braa calls patched"
    apfs_out_lines.append(".section __TEXT,__text,regular,pure_instructions")
    apfs_out_lines.append(".p2align 2")
    for rn, rm in sorted(apfs_pac_pairs):
        tmp = next(r for r in (17, 16, 15, 14, 13) if r not in (rn, rm))
        lbl = f"_rvn_apfs_pac_call_x{rn}_x{rm}"
        apfs_out_lines.extend([
            f".globl {lbl}",
            f"{lbl}:",
            f"    mov x{tmp}, x{rn}",
            f"    xpaci x{tmp}",
            f"    cmp x{tmp}, x{rn}",
            "    b.ne 1f",
            f"    br x{rn}",
            "1:",
            f"    braa x{rn}, x{rm}",
        ])
    apfs_asm_out = OUTPUT / "apfs-kernel-pac.S"
    apfs_asm_out.write_text(chr(10).join(apfs_out_lines) + chr(10))
    apfs_obj_out = OUTPUT / "apfs-kernel.o"
    subprocess.run(["/usr/bin/clang", "-target", "aarch64-apple-darwin19.6", "-march=armv8.3-a", "-c", str(apfs_asm_out), "-o", str(apfs_obj_out)], check=True)
    print(f"APFS PAC ABI: wrapped {apfs_patched_calls} blraa/braa calls across {len(apfs_pac_pairs)} register pairs")
    apfs_lib_for_link = OUTPUT / "libapfs_kernel.a"
    shutil.copy2(APFS_LIB, apfs_lib_for_link)
    subprocess.run(["llvm-ar", "r", str(apfs_lib_for_link), str(apfs_obj_out)], check=True)
command.insert(-2, f"-Wl,-force_load,{apfs_lib_for_link}")
for obj in es_objects:
    command.insert(-2, str(obj))

# Replace builtin-info.xml
old_info_idx = command.index(f"-Wl,-sectcreate,__DATA_CONST,__builtin_info,{ARM}/build/runtime/storage/builtin-info.xml")
command[old_info_idx] = f"-Wl,-sectcreate,__DATA_CONST,__builtin_info,{out_xml}"
# Set output path
command[-1] = str(CANDIDATE)

filelist_pos = command.index("-filelist") + 1
original_list = Path(command[filelist_pos]).read_text()
mt_src = (ROOT / "src/ravynos/Kernel/xnu/osfmk/arm64/machine_task.c").read_text()
mt_old = """void
ravyn_kernel_pauth_enter(void)
{
    if (__atomic_load_n(&ravyn_kernel_pauth_ready, __ATOMIC_ACQUIRE)) {
        ravyn_pauth_install(ravyn_kernel_pauth_keys, TRUE);
    }
}"""
mt_new = """void
ravyn_kernel_pauth_enter(void)
{
    if (__atomic_load_n(&ravyn_kernel_pauth_ready, __ATOMIC_ACQUIRE)) {
        ravyn_pauth_install(ravyn_kernel_pauth_keys, TRUE);
    } else if (ravyn_arm64e_reference_enabled()) {
        uint64_t control;
        __asm__ volatile("mrs %0, SCTLR_EL1" : "=r"(control));
        if (control & RAVYN_PAUTH_CONTROL_BITS) {
            control &= ~RAVYN_PAUTH_CONTROL_BITS;
            __asm__ volatile("msr SCTLR_EL1, %0; isb" :: "r"(control) : "memory");
        }
    }
}"""
assert mt_src.count(mt_old) == 1
mt_patched = OUTPUT / "machine_task.c"
mt_text = mt_src.replace(mt_old, mt_new)
if options.legacy_iokit_data_pointers:
    # The host is compiled for ARM64, while donor constructors target ARM64e.
    # Keep code authentication; use a consistent raw data-pointer ABI in EL1.
    # The EL0 restore installs the complete user ABI independently.
    target = "    control |= RAVYN_PAUTH_CONTROL_BITS;"
    assert mt_text.count(target) == 1
    mt_text = mt_text.replace(target, target + """
    if (k == ravyn_kernel_pauth_keys)
        control &= ~((1ULL << 27) | (1ULL << 13));""")
    target = "    int correct = (mismatch == 0) && (current & RAVYN_PAUTH_CONTROL_BITS) == RAVYN_PAUTH_CONTROL_BITS;"
    assert mt_text.count(target) == 1
    mt_text = mt_text.replace(target, """    const uint64_t data_bits = (1ULL << 27) | (1ULL << 13);
    const uint64_t required = RAVYN_PAUTH_CONTROL_BITS & ~data_bits;
    int correct = mismatch == 0 && (current & required) == required && !(current & data_bits);""")
    target = "    __atomic_store_n(&ravyn_kernel_pauth_ready, TRUE, __ATOMIC_RELEASE);"
    assert mt_text.count(target) == 1
    mt_text = mt_text.replace(target, target + """
    uint64_t original = (uintptr_t)ravyn_kernel_pauth_keys;
    uint64_t code = original, data = original;
    uint64_t modifier = 0x1234;
    __asm__ volatile(".arch_extension pauth\\n\\tpacia %0, %1" : "+r"(code) : "r"(modifier));
    uint64_t wrong = code, wrong_modifier = modifier ^ 1;
    __asm__ volatile(".arch_extension pauth\\n\\tautia %0, %1" : "+r"(code) : "r"(modifier));
    __asm__ volatile(".arch_extension pauth\\n\\tautia %0, %1" : "+r"(wrong) : "r"(wrong_modifier));
    __asm__ volatile(".arch_extension pauth\\n\\tpacda %0, %1" : "+r"(data) : "r"(modifier));
    if (code != original || wrong == original || data != original)
        panic("Legacy IOKit pointer ABI self-test failed");
    printf("RAVYN_KERNEL_POINTER_ABI: code PAC positive/negative pass; raw EL1 data pointers\\n");
""")
if options.plain_arm64_el1:
    st_anchor = "ravyn_kernel_pauth_status(void)\n{\n"
    st_add = (
        "ravyn_kernel_pauth_status(void)\n{\n"
        "    if (ravyn_arm64e_xlate_active()) {\n"
        "        return 1; /* Plain ARMv8.2-A EL1 PAC-stripped kernel */\n"
        "    }\n"
    )
    assert st_anchor in mt_text, "ravyn_kernel_pauth_status not found"
    mt_text = mt_text.replace(st_anchor, st_add, 1)
mt_patched.write_text(mt_text)
mt_obj = OUTPUT / "machine_task.o"
mt_cmd = shlex.split((UTIL / "machine-task-compile.txt").read_text())
mt_cmd[mt_cmd.index("-MF") + 1] = str(OUTPUT / "machine_task.d")
mt_cmd[mt_cmd.index("-o") + 1] = str(mt_obj)
mt_cmd[mt_cmd.index(str(ROOT / "src/ravynos/Kernel/xnu/osfmk/arm64/machine_task.c"))] = str(mt_patched)
subprocess.run(mt_cmd, cwd=XNU / "osfmk/DEVELOPMENT", check=True)

if options.trace_libkern_allocations:
    source = ROOT / "src/ravynos/Kernel/xnu/osfmk/kern/kalloc.c"
    text = source.read_text()
    marker = "\t\tif (kmem_alloc_flags(alloc_map, (vm_offset_t *)&addr, size, tag,"
    assert text.count(marker) == 1
    trace = """
        if (tag == VM_KERN_MEMORY_LIBKERN && size >= 128 * 1024) {
            static unsigned count;
            const unsigned index = __atomic_fetch_add(&count, 1, __ATOMIC_RELAXED);
            if (index < 32 || (index < 256 && size >= 256 * 1024 * 1024))
                printf("RAVYN_LIBKERN_ALLOC index=%u size=%llu site=%p caller=%p\\n",
                    index, (unsigned long long)size, site, __builtin_return_address(0));
        }
"""
    patched = OUTPUT / "kalloc.c"
    patched.write_text(text.replace(marker, trace + marker, 1))
    obj = OUTPUT / "kalloc.o"
    command_flags = mt_cmd.copy()
    command_flags[command_flags.index(str(mt_patched))] = str(patched)
    command_flags[command_flags.index("-MF") + 1] = str(OUTPUT / "kalloc.d")
    command_flags[command_flags.index("-o") + 1] = str(obj)
    canonical = XNU / "osfmk/DEVELOPMENT"
    subprocess.run(command_flags, cwd=canonical, check=True)
    original = str(canonical / "kalloc.o")
    assert original_list.count(original) == 1
    original_list = original_list.replace(original, str(obj))

# Guard VM_KERN_MEMORY_NONE in vm_map_wire_external (translated AMFI kext calls vm_tag_bt() -> 0 on ad-hoc signed arm64 binaries)
vm_map_src = (ROOT / "src/ravynos/Kernel/xnu/osfmk/vm/vm_map.c").read_text()
vm_wire_old = "\tkret = vm_map_wire_nested(map, start, end, caller_prot, vm_tag_bt(),\n\t    user_wire, (pmap_t)NULL, 0, NULL);"
vm_wire_new = (
    "\tvm_tag_t _ravyn_tag = vm_tag_bt();\n"
    "\tif (_ravyn_tag == VM_KERN_MEMORY_NONE)\n"
    "\t\t_ravyn_tag = VM_KERN_MEMORY_OSFMK;\n"
    "\tkret = vm_map_wire_nested(map, start, end, caller_prot, _ravyn_tag,\n"
    "\t    user_wire, (pmap_t)NULL, 0, NULL);"
)
assert vm_map_src.count(vm_wire_old) == 1, "vm_map_wire_external anchor not found"
vm_map_text = vm_map_src.replace(vm_wire_old, vm_wire_new, 1)
vm_ext_old = "\t    vm_tag_bt(),\n\t    user_wire,\n\t    (pmap_t)NULL,\n\t    0,\n\t    physpage_p);"
vm_ext_new = "\t    (vm_tag_bt() == VM_KERN_MEMORY_NONE ? VM_KERN_MEMORY_OSFMK : vm_tag_bt()),\n\t    user_wire,\n\t    (pmap_t)NULL,\n\t    0,\n\t    physpage_p);"
if vm_ext_old in vm_map_text:
    vm_map_text = vm_map_text.replace(vm_ext_old, vm_ext_new, 1)
vm_map_patched = OUTPUT / "vm_map.c"
vm_map_patched.write_text(vm_map_text)
vm_map_obj = OUTPUT / "vm_map.o"
vm_map_cmd = mt_cmd.copy()
vm_map_cmd[vm_map_cmd.index(str(mt_patched))] = str(vm_map_patched)
vm_map_cmd[vm_map_cmd.index("-MF") + 1] = str(OUTPUT / "vm_map.d")
vm_map_cmd[vm_map_cmd.index("-o") + 1] = str(vm_map_obj)
subprocess.run(vm_map_cmd, cwd=XNU / "osfmk/DEVELOPMENT", check=True)
old_vm_map = str(XNU / "osfmk/DEVELOPMENT/vm_map.o")
assert original_list.count(old_vm_map) == 1
original_list = original_list.replace(old_vm_map, str(vm_map_obj))

original_list = original_list.replace(str(XNU / "osfmk/DEVELOPMENT/machine_task.o"), str(mt_obj))
original_list = original_list.replace(str(XNU / "bsd/DEVELOPMENT/kern_exec.o"), str(UTIL / "kern_exec.o"))
# Replace kern_ravyn_rootless.o with patched_obj
old_mach_loader = XNU / "bsd/DEVELOPMENT/mach_loader.o"
assert original_list.count(str(old_mach_loader)) == 1
original_list = original_list.replace(str(old_mach_loader), str(mach_loader_obj))
for _old_bsd_obj, _new_bsd_obj in bsd_exit_replacements.items():
    assert original_list.count(_old_bsd_obj) == 1, _old_bsd_obj
    original_list = original_list.replace(_old_bsd_obj, _new_bsd_obj)
# Support ravyn_csr=0x... boot-arg on ARM64 BCM2837 so developer SIP-disabled mode unlocks /Library/GPUBundles Metal plugins
csr_src = (ROOT / "src/ravynos/Kernel/xnu/bsd/kern/kern_csr.c").read_text()
csr_old = "\t\tcsr_arm_config = CSR_ALLOW_DEVICE_CONFIGURATION;\n\t}\n}"
csr_new = (
    "\t\tcsr_arm_config = CSR_ALLOW_DEVICE_CONFIGURATION;\n"
    "\t}\n"
    "\tcsr_config_t _ravyn_csr = 0;\n"
    "\tif (PE_parse_boot_argn(\"ravyn_csr\", &_ravyn_csr, sizeof(_ravyn_csr))) {\n"
    "\t\tcsr_arm_config |= _ravyn_csr;\n"
    "\t}\n"
    "}"
)
assert csr_src.count(csr_old) == 1, "kern_csr.c anchor not found"
csr_patched = OUTPUT / "kern_csr.c"
csr_patched.write_text(csr_src.replace(csr_old, csr_new, 1))
csr_obj = OUTPUT / "kern_csr.o"
csr_cmd = [str(csr_patched) if x == str(patched_src) else
           str(csr_obj) if x == str(patched_obj) else x for x in rootless_cmd]
subprocess.run(csr_cmd, cwd=XNU / "bsd/DEVELOPMENT", check=True)
old_kern_csr = str(XNU / "bsd/DEVELOPMENT/kern_csr.o")
assert original_list.count(old_kern_csr) == 1
original_list = original_list.replace(old_kern_csr, str(csr_obj))

old_vfs_subr = XNU / "bsd/DEVELOPMENT/vfs_subr.o"
assert original_list.count(str(old_vfs_subr)) == 1
original_list = original_list.replace(str(old_vfs_subr), str(vfs_subr_obj))
old_rootless = XNU / "bsd/DEVELOPMENT/kern_ravyn_rootless.o"
original_list = original_list.replace(str(old_rootless), str(patched_obj))
es_replacements.update(container_replacements)
for original, replacement in es_replacements.items():
    assert original_list.count(original) == 1, original
    original_list = original_list.replace(original, replacement)


old_registry = XNU / "iokit/DEVELOPMENT/IORegistryEntry.cpo"
assert original_list.count(str(old_registry)) == 1
original_list = original_list.replace(str(old_registry), str(registry_obj))
old_service = XNU / "iokit/DEVELOPMENT/IOService.cpo"
assert original_list.count(str(old_service)) == 1
original_list = original_list.replace(str(old_service), str(service_obj))
old_pe = XNU / "iokit/DEVELOPMENT/IOPlatformExpert.cpo"
assert original_list.count(str(old_pe)) == 1
original_list = original_list.replace(str(old_pe), str(pe_obj))
old_nvram = XNU / "iokit/DEVELOPMENT/IONVRAM.cpo"
assert original_list.count(str(old_nvram)) == 1
original_list = original_list.replace(str(old_nvram), str(nvram_obj))
if options.adapt_probe:
    old_user_client = XNU / "iokit/DEVELOPMENT/IOUserClient.cpo"
    assert original_list.count(str(old_user_client)) == 1
    original_list = original_list.replace(str(old_user_client), str(user_client_obj))
    old_dictionary = XNU / "libkern/DEVELOPMENT/OSDictionary.cpo"
    assert original_list.count(str(old_dictionary)) == 1
    original_list = original_list.replace(str(old_dictionary), str(dictionary_obj))


if iokit_pageable_obj is not None:
    old_iolib = str(XNU / "iokit/DEVELOPMENT/IOLib.cpo")
    assert original_list.count(old_iolib) == 1
    original_list = original_list.replace(old_iolib, str(iokit_pageable_obj))

xlate_obj = str(XNU / "osfmk/DEVELOPMENT/ravyn_arm64e_xlate.o")
if Path(xlate_obj).exists() and xlate_obj not in original_list:
    original_list = original_list.rstrip() + "\n" + xlate_obj + "\n"
link_filelist = OUTPUT / "link-apfs.filelist"
link_filelist.write_text(original_list)
command[filelist_pos] = str(link_filelist)

env = os.environ.copy()
env["LD_LIBRARY_PATH"] = f"{ROOT}/build/host/lib:{TC}/lib"
logpath = OUTPUT / "kernel-link.log"
with logpath.open("w") as log:
    subprocess.run(command, cwd=XNU, env=env, stdout=log, stderr=subprocess.STDOUT, check=True)

if options.plain_arm64_el1:
    import struct as _st
    kbytes = bytearray(CANDIDATE.read_bytes())
    magic, cputype, cpusub, ftype, ncmds, sizeofcmds, flags, _res = _st.unpack_from("<IIIIIIII", kbytes, 0)
    assert magic == 0xFEEDFACF, f"Unexpected Mach-O magic 0x{magic:x}"
    pos = 32
    stats = {"ret": 0, "blr": 0, "br": 0, "pac_aut": 0, "xpac": 0, "eret": 0}
    forbidden = {"ldra": 0, "pacga": 0}
    for _ in range(ncmds):
        cmd, csz = _st.unpack_from("<II", kbytes, pos)
        if cmd == 0x19:  # LC_SEGMENT_64
            nsects = _st.unpack_from("<I", kbytes, pos + 64)[0]
            sp = pos + 72
            for _s in range(nsects):
                addr, size, foff, align, reloff, nreloc, sflags = _st.unpack_from("<QQIIIII", kbytes, sp + 32)
                if (sflags & 0x80000400) and size > 0 and foff + size <= len(kbytes):
                    for o in range(0, size, 4):
                        off = foff + o
                        (w,) = _st.unpack_from("<I", kbytes, off)
                        repl = None
                        if w in (0xD65F0BFF, 0xD65F0FFF):
                            repl = 0xD65F03C0; stats["ret"] += 1
                        elif w in (0xD69F0BFF, 0xD69F0FFF):
                            repl = 0xD69F03E0; stats["eret"] += 1
                        elif (w & 0xFFFFFC00) in (0xD73F0800, 0xD73F0C00) or (w & 0xFFFFFC1F) in (0xD63F081F, 0xD63F0C1F):
                            rn = (w >> 5) & 31
                            repl = 0xD63F0000 | (rn << 5); stats["blr"] += 1
                        elif (w & 0xFFFFFC00) in (0xD71F0800, 0xD71F0C00) or (w & 0xFFFFFC1F) in (0xD61F081F, 0xD61F0C1F):
                            rn = (w >> 5) & 31
                            repl = 0xD61F0000 | (rn << 5); stats["br"] += 1
                        elif (w & 0xFFFFE000) == 0xDAC10000 or (w & 0xFFFFE3E0) == 0xDAC123E0:
                            repl = 0xD503201F; stats["pac_aut"] += 1
                        elif (w & 0xFFFFFBE0) == 0xDAC143E0:
                            repl = 0xD503201F; stats["xpac"] += 1
                        elif (w & 0xFF200400) == 0xF8200400:
                            forbidden["ldra"] += 1
                        elif (w & 0xFFE0FC00) == 0x9AC03000:
                            forbidden["pacga"] += 1
                        if repl is not None:
                            _st.pack_into("<I", kbytes, off, repl)
                sp += 80
        pos += csz
    assert forbidden["ldra"] == 0 and forbidden["pacga"] == 0, f"Unrewritable EL1 PAC ops found: {forbidden}"
    CANDIDATE.write_bytes(bytes(kbytes))
    print(f"PLAIN-ARM64-EL1: stripped {sum(stats.values())} EL1 PAC insns ({stats}); remaining forbidden={forbidden}")

cand_digest = hashlib.sha256(CANDIDATE.read_bytes()).hexdigest()
print(f"Linked {CANDIDATE} ({CANDIDATE.stat().st_size} bytes, SHA-256: {cand_digest})")

(OUTPUT / "candidate-build.json").write_text(json.dumps({
    "kernel_sha256": __import__("hashlib").sha256(CANDIDATE.read_bytes()).hexdigest(),
    "endpointsecurity": options.endpointsecurity,
    "installed_native_policies": options.installed_native_policies,
    "legacy_iokit_data_pointers": options.legacy_iokit_data_pointers,
    "scope": "Experimental candidate; build success is not boot or enforcement acceptance",
}, indent=2) + "\n")
print(f"Step 4: Package into profile {OUT_PROFILE_NAME}...")
base_profile = IMAGES / "arm-recovery-persistent-disk-01"
old_manifest = json.loads((base_profile / "inputs.json").read_text())
uuid_val = old_manifest["platform_uuid"]

prep_script = ARM / "tools/prepare-pi3-kernel.py"
extra_args = (
    "ravyn_rootless_compat=1 ravyn_taskgated_bootstrap=1 ravyn_recovery_hfs=1 bs_data_size=512 "
    "ravyn_recovery_windowserver_trust=1 ravyn_recovery_security_lookup=1 "
    "ravyn_recovery_graphics_lookup=1 ravyn_recovery_notify_lookup=1 "
    "ravyn_recovery_console_lookup=1 ravyn_recovery_objc_trust=1 "
    "ravyn_recovery_agent_lookup=1 ravyn_recovery_ui_lookup=1 "
    "ravyn_recovery_preferences_read=1 ravyn_recovery_render_lookup=1 "
    "ravyn_recovery_storage_lookup=1 ravyn_recovery_ram_disk=1 "
    "ravyn_recovery_font_lookup=1 ravyn_apfs=1"
)

prep_cmd = [
    "python3", str(prep_script),
    "--name", OUT_PROFILE_NAME,
    "--board", "pi5-core",
    *([] if options.plain_arm64_el1 else ["--reference-cpu", "neoverse-v1", "--arm64e-reference"]),
    "--framebuffer",
    "--serial-mode", "3",
    "--kernel", str(CANDIDATE),
    "--ramdisk", str(base_profile / "ramdisk.img"),
    "--recovery-data", str(base_profile / "ramdisk-Data.img"),
    "--recovery-volumes", str(base_profile / "ramdisk-Volumes.img"),
    "--recovery-hardware", str(base_profile / "ramdisk-Hardware.img"),
    "--recovery-environment",
    "--recovery-disk",
    "--emulated-pointer",
    "--platform-uuid", uuid_val,
    "--link-ramdisks",
    "--extra-boot-args", extra_args,
]
subprocess.run(prep_cmd, check=True)

print(f"Successfully packaged {out_profile_dir}!")
