#!/usr/bin/env python3
"""Adapt installed-disk Big Sur Sandbox rootless/boot-media IOKit call sites to host Darwin 19 ABI."""
from pathlib import Path
import mmap
import re
import struct
import subprocess
import sys

RANGES = (
    # _rvn_sbx_rootless_reset_devices + _rvn_sbx_walk_bsd_root_device
    (0xFFFFFE000A689ECC, 0xFFFFFE000A68B9C8),
    # _rvn_sbx_2c740f4 + _rvn_sbx_record_protected_device (after sandbox_bsd_abi's 0x0a68c140 boundary)
    (0xFFFFFE000A68C140, 0xFFFFFE000A68DB78),
)

# (vtable_byte_offset, pac_diversity) -> C ABI helper name (without leading '_')
METHOD_MAP = {
    (0x028, 0x3A87): "rvn_sbx_ins_release",
    (0x020, 0x2E4A): "rvn_sbx_ins_retain",
    (0x148, 0x1AC8): "rvn_sbx_ins_iterator_get_next_object",
    (0x238, 0x2E3B): "rvn_sbx_ins_dict_get_object_cstr",
    (0x2D8, 0x37A5): "rvn_sbx_ins_reg_get_property_cstr",
    (0x168, 0x2987): "rvn_sbx_ins_osstring_get_cstr",
    (0x178, 0x3F20): "rvn_sbx_ins_osstring_is_equal_cstr",
    (0x150, 0xAF75): "rvn_sbx_ins_reg_copy_parent",
    (0x340, 0x1E60): "rvn_sbx_ins_reg_get_child_iter",
    (0x308, 0x5A20): "rvn_sbx_ins_reg_copy_property_cstr",
    (0x170, 0x32FE): "rvn_sbx_ins_osstring_is_equal_str",
    (0x138, 0x5C68): "rvn_sbx_ins_reg_copy_property_plane",
    (0x218, 0x8453): "rvn_sbx_ins_osarray_get_object",
    (0x168, 0xA064): "rvn_sbx_ins_osnumber_u32",
    (0x198, 0xD240): "rvn_sbx_ins_osdata_bytes",
    (0x160, 0xBB9B): "rvn_sbx_ins_osdata_length",
    (0x150, 0xAEC7): "rvn_sbx_ins_osstring_length",
    (0x150, 0x29E8): "rvn_sbx_ins_oscollection_count",
    (0x178, 0xAAC7): "rvn_sbx_ins_reg_iter_next_recursive",
    (0x140, 0x6653): "rvn_sbx_ins_iterator_is_valid",
    (0x188, 0xC116): "rvn_sbx_ins_osnumber_is_equal",
    (0x188, 0x001E): "rvn_sbx_ins_oscollection_copy",
    (0x400, 0xC666): "rvn_sbx_ins_reg_get_path_component",
    (0x178, 0x2773): "rvn_sbx_ins_oscollection_flush",
    (0x198, 0xAEAF): "rvn_sbx_ins_reg_iter_exit_entry",
    (0x1F0, 0x5467): "rvn_sbx_ins_osset_set_object",
    (0x170, 0xBFFA): "rvn_sbx_ins_osnumber_u64",
    (0x970, 0xC149): "rvn_sbx_ins_iomedia_get_content",
    (0x138, 0x783E): "rvn_sbx_ins_iterator_reset",
}

HOST_ABI_CPP = r"""
#include <stddef.h>
#include <stdint.h>

#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSObject.h>
#include <libkern/c++/OSCollection.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSSet.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSData.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/storage/IOMedia.h>

namespace {

template <typename Ret, typename Cls, typename... Args>
static inline Ret call_virtual_xpaci(Cls *obj, Ret (Cls::*pmf)(Args...), Args... args)
{
    // AAPCS64 C++ PMF ABI: virtual flag is bit 0 of adj, vtable byte offset is ptr.
    struct PmfLayout {
        uintptr_t ptr;
        ptrdiff_t adj;
    };
    PmfLayout layout;
    __builtin_memcpy(&layout, &pmf, sizeof(layout));
    uintptr_t this_addr = reinterpret_cast<uintptr_t>(obj) + (layout.adj >> 1);
    if ((layout.adj & 1) == 0) {
        return reinterpret_cast<Ret (*)(void *, Args...)>(layout.ptr)(
            reinterpret_cast<void *>(this_addr), args...);
    }
    uintptr_t vtable = *reinterpret_cast<const uintptr_t *>(this_addr);
    uintptr_t fn = *reinterpret_cast<const uintptr_t *>(vtable + layout.ptr);
    __asm__("xpaci %0" : "+r"(fn));
    return reinterpret_cast<Ret (*)(void *, Args...)>(fn)(
        reinterpret_cast<void *>(this_addr), args...);
}

template <typename Ret, typename Cls, typename... Args>
static inline Ret call_virtual_xpaci_const(const Cls *obj, Ret (Cls::*pmf)(Args...) const, Args... args)
{
    struct PmfLayout {
        uintptr_t ptr;
        ptrdiff_t adj;
    };
    PmfLayout layout;
    __builtin_memcpy(&layout, &pmf, sizeof(layout));
    uintptr_t this_addr = reinterpret_cast<uintptr_t>(obj) + (layout.adj >> 1);
    if ((layout.adj & 1) == 0) {
        return reinterpret_cast<Ret (*)(const void *, Args...)>(layout.ptr)(
            reinterpret_cast<const void *>(this_addr), args...);
    }
    uintptr_t vtable = *reinterpret_cast<const uintptr_t *>(this_addr);
    uintptr_t fn = *reinterpret_cast<const uintptr_t *>(vtable + layout.ptr);
    __asm__("xpaci %0" : "+r"(fn));
    return reinterpret_cast<Ret (*)(const void *, Args...)>(fn)(
        reinterpret_cast<const void *>(this_addr), args...);
}

}  // namespace

extern "C" {

void rvn_sbx_ins_release(const OSMetaClassBase *obj)
{
    if (obj) {
        auto fn = static_cast<void (OSMetaClassBase::*)() const>(&OSMetaClassBase::release);
        call_virtual_xpaci_const(obj, fn);
    }
}

void rvn_sbx_ins_retain(const OSMetaClassBase *obj)
{
    if (obj) {
        auto fn = static_cast<void (OSMetaClassBase::*)() const>(&OSMetaClassBase::retain);
        call_virtual_xpaci_const(obj, fn);
    }
}

const OSMetaClass *rvn_sbx_ins_get_metaclass(const OSMetaClassBase *obj)
{
    return obj ? call_virtual_xpaci_const(obj, &OSMetaClassBase::getMetaClass) : nullptr;
}

OSObject *rvn_sbx_ins_iterator_get_next_object(OSIterator *iter)
{
    return iter ? iter->getNextObject() : nullptr;
}

bool rvn_sbx_ins_iterator_is_valid(OSIterator *iter)
{
    return iter ? iter->isValid() : false;
}

void rvn_sbx_ins_iterator_reset(OSIterator *iter)
{
    if (iter) {
        iter->reset();
    }
}

OSObject *rvn_sbx_ins_dict_get_object_cstr(const OSDictionary *dict, const char *key)
{
    return dict ? dict->getObject(key) : nullptr;
}

OSObject *rvn_sbx_ins_reg_get_property_cstr(const IORegistryEntry *entry, const char *key)
{
    return entry ? entry->IORegistryEntry::getProperty(key) : nullptr;
}

OSObject *rvn_sbx_ins_reg_copy_property_cstr(const IORegistryEntry *entry, const char *key)
{
    return entry ? entry->IORegistryEntry::copyProperty(key) : nullptr;
}

OSObject *rvn_sbx_ins_reg_copy_property_plane(
    const IORegistryEntry *entry, const char *key, const IORegistryPlane *plane, IOOptionBits options)
{
    return entry ? entry->IORegistryEntry::copyProperty(key, plane, options) : nullptr;
}

IORegistryEntry *rvn_sbx_ins_reg_copy_parent(const IORegistryEntry *entry, const IORegistryPlane *plane)
{
    return entry ? entry->IORegistryEntry::copyParentEntry(plane) : nullptr;
}

OSIterator *rvn_sbx_ins_reg_get_child_iter(const IORegistryEntry *entry, const IORegistryPlane *plane)
{
    return entry ? entry->IORegistryEntry::getChildIterator(plane) : nullptr;
}

bool rvn_sbx_ins_reg_get_path_component(
    const IORegistryEntry *entry, char *path, int *length, const IORegistryPlane *plane)
{
    return entry ? entry->IORegistryEntry::getPathComponent(path, length, plane) : false;
}

const char *rvn_sbx_ins_osstring_get_cstr(const OSString *str)
{
    return str ? str->getCStringNoCopy() : nullptr;
}

bool rvn_sbx_ins_osstring_is_equal_cstr(const OSString *str, const char *cstr)
{
    return str ? str->isEqualTo(cstr) : false;
}

bool rvn_sbx_ins_osstring_is_equal_str(const OSString *str, const OSString *other)
{
    return str ? str->isEqualTo(other) : false;
}

unsigned int rvn_sbx_ins_osstring_length(const OSString *str)
{
    return str ? str->getLength() : 0;
}

OSObject *rvn_sbx_ins_osarray_get_object(const OSArray *arr, unsigned int idx)
{
    return arr ? arr->getObject(idx) : nullptr;
}

unsigned int rvn_sbx_ins_osnumber_u32(const OSNumber *num)
{
    return num ? num->unsigned32BitValue() : 0;
}

unsigned long long rvn_sbx_ins_osnumber_u64(const OSNumber *num)
{
    return num ? num->unsigned64BitValue() : 0;
}

bool rvn_sbx_ins_osnumber_is_equal(const OSNumber *num, const OSNumber *other)
{
    return num ? num->isEqualTo(other) : false;
}

const void *rvn_sbx_ins_osdata_bytes(const OSData *data)
{
    return data ? data->getBytesNoCopy() : nullptr;
}

unsigned int rvn_sbx_ins_osdata_length(const OSData *data)
{
    return data ? data->getLength() : 0;
}

unsigned int rvn_sbx_ins_oscollection_count(const OSCollection *col)
{
    return col ? col->getCount() : 0;
}

OSCollection *rvn_sbx_ins_oscollection_copy(OSCollection *col, OSDictionary *cycle_dict)
{
    return col ? col->copyCollection(cycle_dict) : nullptr;
}

void rvn_sbx_ins_oscollection_flush(OSCollection *col)
{
    if (col) {
        col->flushCollection();
    }
}

IORegistryEntry *rvn_sbx_ins_reg_iter_next_recursive(IORegistryIterator *iter)
{
    return iter ? iter->getNextObjectRecursive() : nullptr;
}

bool rvn_sbx_ins_reg_iter_exit_entry(IORegistryIterator *iter)
{
    return iter ? iter->exitEntry() : false;
}

bool rvn_sbx_ins_osset_set_object(OSSet *set, const OSMetaClassBase *obj)
{
    return set ? set->setObject(obj) : false;
}

const char *rvn_sbx_ins_iomedia_get_content(const IOMedia *media)
{
    return media ? media->IOMedia::getContent() : nullptr;
}

}  // extern "C"
"""


def build(root: Path, output: Path):
    bootkc = root / "arm64/build/bigsur-kc-20g165/kernelcache.release.mac13g.macho"
    orig_dir = root / "arm64/build/recovery-native-sandbox-85"
    stem = "sandbox-kernel-iokit-bsd-filter-media-cred-amfi-proc-disk-root-containers-services-stash-properties-metaclass-qtn"
    orig_s = orig_dir / f"{stem}.S"
    orig_o = orig_dir / f"{stem}.o"

    sys.path.insert(0, str(root / "arm64/build/recovery-native-sandbox-82"))
    from bootkc import KernelCollection

    with bootkc.open("rb") as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as image:
        kc = KernelCollection(stream, image)
        sbx = kc.member("com.apple.security.sandbox")
        vbase, vsize, fbase, _ = kc.segments(sbx)["__TEXT_EXEC"]
        # Decode original instructions in each unadapted RANGES interval
        patches = {}
        patched_calls = 0
        for rstart, rend in RANGES:
            assert vbase <= rstart < rend <= vbase + vsize
            fstart = fbase + (rstart - vbase)
            fend = fbase + (rend - vbase)
            for foff in range(fstart, fend, 4):
                insn = struct.unpack_from("<I", image, foff)[0]
                # blraa x9, x8 (0xd73f0928) / blraa x8, x16 (0xd73f0910) / braa x2, x1 (0xd71f0841)
                is_blraa = (insn & 0xFFFFFC00) == 0xD73F0800
                is_braa = (insn & 0xFFFFFC00) == 0xD71F0800
                if not (is_blraa or is_braa):
                    continue

                # Look back up to 14 instructions for b.eq
                beq_off = None
                for back in range(1, 15):
                    bo = foff - back * 4
                    if bo < fstart:
                        break
                    bi = struct.unpack_from("<I", image, bo)[0]
                    if (bi & 0xFF00001F) == 0x54000000:  # b.eq
                        beq_off = bo
                        break
                assert beq_off is not None, f"No b.eq before {hex(vbase + foff - fbase)}"

                off_v = None
                div = None
                nops = []
                for p in range(beq_off + 8, foff, 4):
                    pi = struct.unpack_from("<I", image, p)[0]
                    if is_braa:
                        if (pi & 0xFFC003FF) == 0x91000201:  # add x1, x16, #imm
                            off_v = (pi >> 10) & 0xFFF
                            nops.append(p)
                        elif (pi & 0xFFC003FF) == 0xF9400202:  # ldr x2, [x16, #imm]
                            off_v = ((pi >> 10) & 0xFFF) * 8
                            nops.append(p)
                        elif (pi & 0xFFE0001F) == 0xF2E00001:  # movk x1, #imm16, lsl #48
                            div = (pi >> 5) & 0xFFFF
                            nops.append(p)
                    else:
                        if (pi & 0xFFC003FF) == 0x91000208:  # add x8, x16, #imm
                            off_v = (pi >> 10) & 0xFFF
                            nops.append(p)
                        elif (pi & 0xFFC003FF) == 0xF9400209:  # ldr x9, [x16, #imm]
                            off_v = ((pi >> 10) & 0xFFF) * 8
                            nops.append(p)
                        elif (pi & 0xFFE00FFF) == 0xF8400E08:  # ldr x8, [x16, #simm9]!
                            imm9 = (pi >> 12) & 0x1FF
                            off_v = imm9 - 512 if (imm9 & 0x100) else imm9
                            nops.append(p)
                        elif (pi & 0xFFE0001F) in (0xF2E00008, 0xF2E00010):  # movk x8/x16, #div, lsl #48
                            div = (pi >> 5) & 0xFFFF
                            nops.append(p)

                assert off_v is not None and div is not None, (
                    f"Failed decode at {hex(vbase + foff - fbase)}: off={off_v} div={div}"
                )
                helper = METHOD_MAP[(off_v, div)]
                for p in nops:
                    patches[p] = "nop"
                patches[foff] = f"{'b' if is_braa else 'bl'} _{helper}"
                patched_calls += 1

    assert patched_calls == 152, f"Expected 152 patched calls, got {patched_calls}"

    # Rewrite ORIG_S splitting .incbin directives at any patch offset
    inc_re = re.compile(r'^\.incbin\s+"([^"]+)",\s*(\d+),\s*(\d+)\s*$')
    applied = set()
    out_lines = []
    for line in orig_s.read_text().splitlines():
        if line in ("bl _ravyn_native_sandbox_get_metaclass", "b _ravyn_native_sandbox_get_metaclass"):
            out_lines.append(line.replace("_ravyn_native_sandbox_get_metaclass", "_rvn_sbx_ins_get_metaclass"))
            continue
        m = inc_re.match(line)
        if not m:
            out_lines.append(line)
            continue
        inc_path, start_s, len_s = m.group(1), int(m.group(2)), int(m.group(3))
        end_s = start_s + len_s
        hits = [p for p in sorted(patches) if start_s <= p < end_s]
        if not hits:
            out_lines.append(line)
            continue
        cur = start_s
        for p in hits:
            assert p + 4 <= end_s and (p - start_s) % 4 == 0
            if cur < p:
                out_lines.append(f'.incbin "{inc_path}", {cur}, {p - cur}')
            out_lines.append(patches[p])
            applied.add(p)
            cur = p + 4
        if cur < end_s:
            out_lines.append(f'.incbin "{inc_path}", {cur}, {end_s - cur}')

    assert applied == set(patches), f"Unapplied patches: {len(patches) - len(applied)}"

    output.mkdir(parents=True, exist_ok=True)
    patched_s = output / "sandbox-kernel-installed.S"
    patched_o = output / "sandbox-kernel-installed.o"
    abi_cpp = output / "sandbox-installed-host-abi.cpp"
    abi_o = output / "sandbox-installed-host-abi.o"

    patched_s.write_text("\n".join(out_lines) + "\n")
    subprocess.run(
        ["clang", "-target", "arm64-apple-macos10.15", "-c", str(patched_s), "-o", str(patched_o)],
        check=True,
    )

    abi_cpp.write_text(HOST_ABI_CPP)
    xnu_inc = root / "src/ravynos/Kernel/xnu"
    exp_hdrs = root / "arm64/build/xnu/EXPORT_HDRS"
    sdk_inc = root / "build/Developer/Platforms/ravynOS.platform/Developer/SDKs/ravynOS.sdk/usr/local/include/kernel"
    iostorage_inc = root / "src/ravynos/Kernel/Extensions/IOStorageFamily"
    subprocess.run(
        [
            "/usr/bin/clang++",
            "-std=gnu++17",
            "-fapple-kext",
            "-fblocks",
            f"-I{xnu_inc}/iokit",
            f"-I{xnu_inc}/libkern",
            f"-I{iostorage_inc}",
            "-target",
            "aarch64-apple-darwin19.6",
            "-march=armv8.3-a",
            "-mkernel",
            "-nostdinc",
            "-ffreestanding",
            "-fno-builtin",
            "-O2",
            "-DARM64_BOARD_CONFIG_BCM2837",
            "-DCONFIG_EMBEDDED=1",
            "-DDEVELOPMENT=1",
            "-DCONFIG_MACF=1",
            "-DCONFIG_CSR=1",
            "-DKERNEL",
            "-DKERNEL_PRIVATE",
            "-DXNU_KERNEL_PRIVATE",
            "-DPRIVATE",
            "-DMACH",
            "-DXNU_TARGET_OS_OSX",
            "-DPLATFORM_MacOSX",
            "-include",
            str(root / "arm64/build/include/TargetConditionals.h"),
            f"-I{xnu_inc}",
            f"-I{xnu_inc}/osfmk",
            "-I.",
            f"-I{xnu_inc}/bsd",
            f"-I{exp_hdrs}/bsd",
            f"-I{exp_hdrs}/osfmk",
            f"-I{exp_hdrs}/libkern",
            f"-I{exp_hdrs}/iokit",
            f"-I{exp_hdrs}/pexpert",
            f"-I{exp_hdrs}/libsa",
            f"-I{exp_hdrs}/security",
            f"-I{exp_hdrs}/san",
            f"-I{xnu_inc}/EXTERNAL_HEADERS",
            f"-I{sdk_inc}",
            "-c",
            str(abi_cpp),
            "-o",
            str(abi_o),
        ],
        check=True,
    )

    print(f"Installed Sandbox ABI: patched {patched_calls} calls ({len(patches)} insns) -> {patched_o.name}, {abi_o.name}")
    return {str(orig_o): str(patched_o)}, [str(abi_o)]


if __name__ == "__main__":
    out_dir = Path(sys.argv[1]) if len(sys.argv) > 1 else Path("/tmp/test_sbx_out")
    rep, extra = build(Path("/mnt/build/ravynOS"), out_dir)
    print("Replacements:", rep)
    print("Extra:", extra)
