// SPDX-License-Identifier: MIT
#pragma once
/* Fake IOMemoryDescriptors for the storage drivers' host tests, with the kernel's rules: each type answers
 * getPhysicalSegment through its vtable, and asking a type that isn't an IOGeneralMemoryDescriptor without
 * kIOMemoryMapperNone panics. */

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "vma2_kpi.hpp"

using namespace malum;

inline int g_failures = 0;
inline const char *g_case = "";

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s [%s]\n", __FILE__, __LINE__, #cond, g_case);                \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

namespace fake {

inline constexpr uint64_t kPhysBase = 0x40000000ULL;
inline constexpr uint64_t kRam = 64ULL << 20;
inline constexpr uint32_t kMapperNone = 0x800u;

alignas(16384) inline uint8_t g_ram[kRam];
inline int g_panics, g_unknown_calls, g_maps, g_buffers;
inline bool g_copying; /* readBytes/writeBytes is asking, not the driver */

inline uint8_t *at(uint64_t pa) {
    return g_ram + (pa - kPhysBase);
}

enum class Type { General, Buffer, Sub, Breaker, Deblocker, Multi, Unknown };

struct Descriptor {
    void *const *vtable;
    Type type;
    IODirection direction;
    uint64_t length;
    std::vector<std::pair<uint64_t, uint64_t>> runs; /* General, Buffer: physical address, bytes */
    std::vector<Descriptor *> parts;                 /* the parent, or a multi descriptor's members */
    uint64_t start = 0ULL;                           /* Sub, Breaker */

    IOMemoryDescriptor *md() { return reinterpret_cast<IOMemoryDescriptor *>(this); }
    bool general() const { return type == Type::General || type == Type::Buffer; }
    bool sub() const { return type == Type::Sub || type == Type::Breaker; }
};

inline Descriptor *of(const void *md) {
    return static_cast<Descriptor *>(const_cast<void *>(md));
}

inline uint64_t ask(Descriptor *d, uint64_t offset, uint64_t *length, uint32_t options) {
    using Get = uint64_t (*)(Descriptor *, uint64_t, uint64_t *, uint32_t);
    return reinterpret_cast<Get>(d->vtable[kpi::kSlotMdGetPhysicalSegment])(d, offset, length, options);
}

inline uint64_t own_segment(Descriptor *d, uint64_t offset, uint64_t *length, uint32_t options) {
    *length = 0ULL;
    if (offset >= d->length) return 0ULL;
    if (d->general()) {
        for (const auto &[pa, bytes] : d->runs) {
            if (offset < bytes) {
                *length = bytes - offset;
                return pa + offset;
            }
            offset -= bytes;
        }
        return 0ULL;
    }
    if (!(options & kMapperNone)) {
        ++g_panics;
        return 0ULL;
    }
    if (d->type == Type::Unknown && !g_copying) ++g_unknown_calls;
    const uint64_t left = d->length - offset;
    uint64_t pa = 0ULL;
    if (d->type == Type::Multi) {
        for (Descriptor *part : d->parts) {
            if (offset < part->length) {
                pa = ask(part, offset, length, options);
                break;
            }
            offset -= part->length;
        }
    } else {
        pa = ask(d->parts[0], offset + d->start, length, options);
    }
    if (*length > left) *length = left;
    return pa;
}

inline void *const *vtable() {
    static void *slots[128];
    slots[kpi::kSlotMdGetPhysicalSegment] = reinterpret_cast<void *>(&own_segment);
    return slots;
}

inline Descriptor make(Type type, IODirection direction, uint64_t length) {
    return {vtable(), type, direction, length, {}, {}, 0ULL};
}

/* length bytes in runs of up to run bytes that aren't next to each other. Nothing maps them contiguously
 * here: a map only has to exist, as the drivers use it for cache maintenance alone. */
inline Descriptor general(IODirection direction, uint64_t length, uint64_t phys, uint64_t run) {
    Descriptor d = make(Type::General, direction, length);
    for (uint64_t done = 0ULL; done < length; done += run, phys += 2ULL * run)
        d.runs.push_back({phys, length - done < run ? length - done : run});
    return d;
}

inline Descriptor wrap(Type type, std::vector<Descriptor *> parts, uint64_t start, uint64_t length) {
    Descriptor d = make(type, parts[0]->direction, length);
    d.parts = parts;
    d.start = start;
    return d;
}

inline bool maps(const Descriptor *d) {
    if (d->sub()) return maps(d->parts[0]);
    return d->general() || d->type == Type::Unknown;
}

inline uint64_t copy(Descriptor *d, uint64_t offset, uint8_t *bytes, uint64_t length, bool into) {
    uint64_t done = 0ULL;
    g_copying = true;
    while (done < length) {
        uint64_t n = 0ULL;
        const uint64_t pa = ask(d, offset + done, &n, kMapperNone);
        if (!pa || !n) break;
        if (n > length - done) n = length - done;
        if (into)
            std::memcpy(at(pa), bytes + done, n);
        else
            std::memcpy(bytes + done, at(pa), n);
        done += n;
    }
    g_copying = false;
    return done;
}

} // namespace fake

extern "C" {
void malum_darwin_iolog_tramp(const char *, const uint64_t *, size_t) {}
const OSObject *kpi_OSMetaClassBase_metaCast(const OSObject *self, const char *name) {
    const auto *d = fake::of(self);
    const bool yes = (!std::strcmp(name, "IOGeneralMemoryDescriptor") && d->general()) ||
                     (!std::strcmp(name, "IOSubMemoryDescriptor") && d->sub());
    return yes ? self : nullptr;
}
/* IOGeneralMemoryDescriptor's function, whatever the type: without a mapper option it panics for others. */
addr64_t kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(IOMemoryDescriptor *self, IOByteCount offset,
                                                          IOByteCount *length, IOOptionBits options) {
    return fake::own_segment(fake::of(self), offset, length, options);
}
IOMemoryMap *kpi_IOMemoryDescriptor_map(IOMemoryDescriptor *self, IOOptionBits) {
    if (!fake::maps(fake::of(self))) return nullptr;
    ++fake::g_maps;
    return reinterpret_cast<IOMemoryMap *>(&fake::g_maps);
}
uintptr_t kpi_IOMemoryMap_getVirtualAddress(IOMemoryMap *) {
    return reinterpret_cast<uintptr_t>(fake::g_ram);
}
void kpi_OSObject_release(const OSObject *self) {
    if (reinterpret_cast<const int *>(self) == &fake::g_maps) {
        --fake::g_maps;
        return;
    }
    --fake::g_buffers;
    delete fake::of(self);
}
IOBufferMemoryDescriptor *kpi_IOBufferMemoryDescriptor_withOptions(IOOptionBits direction, size_t length,
                                                                   size_t) {
    ++fake::g_buffers;
    auto *d = new fake::Descriptor(fake::general(direction, length, fake::kPhysBase + (56ULL << 20), length));
    d->type = fake::Type::Buffer;
    return reinterpret_cast<IOBufferMemoryDescriptor *>(d);
}
void *kpi_IOBufferMemoryDescriptor_getBytesNoCopy(IOBufferMemoryDescriptor *self) {
    return fake::at(fake::of(self)->runs[0].first);
}
IOReturn kpi_IOGeneralMemoryDescriptor_prepare(IOMemoryDescriptor *, IODirection) {
    return kIOReturnSuccess;
}
IOReturn kpi_IOGeneralMemoryDescriptor_complete(IOMemoryDescriptor *, IODirection) {
    return kIOReturnSuccess;
}
IODirection kpi_IOMemoryDescriptor_getDirection(const IOMemoryDescriptor *self) {
    return fake::of(self)->direction;
}
IOByteCount kpi_IOMemoryDescriptor_getLength(const IOMemoryDescriptor *self) {
    return fake::of(self)->length;
}
IOByteCount kpi_IOMemoryDescriptor_readBytes(IOMemoryDescriptor *self, IOByteCount offset, void *bytes,
                                             IOByteCount length) {
    return fake::copy(fake::of(self), offset, static_cast<uint8_t *>(bytes), length, false);
}
IOByteCount kpi_IOMemoryDescriptor_writeBytes(IOMemoryDescriptor *self, IOByteCount offset, const void *bytes,
                                              IOByteCount length) {
    return fake::copy(fake::of(self), offset, static_cast<uint8_t *>(const_cast<void *>(bytes)), length,
                      true);
}
}

namespace fake {

inline uint8_t pattern(uint64_t byte, uint8_t salt) {
    return static_cast<uint8_t>((byte * 2654435761ULL) >> 21) ^ salt;
}

/* Runs request(descriptor, block, bytes) -> bytes moved, for each type of descriptor, size and direction, and
 * compares what arrived. disk holds the medium. */
template <typename Request> void every_type(uint8_t *disk, uint64_t disk_bytes, Request request) {
    constexpr uint64_t kSizes[] = {512u, 4096u, 65536u, 524288u, 1048576u, 4194304u};
    constexpr uint64_t kSkip = 16384u; /* where a wrapped part starts in its parent */
    static const struct {
        const char *name;
        int kind;
        bool direct;
    } kinds[] = {
        {"general", 0, true},           {"part of a general", 1, true},    {"breaker", 2, true},
        {"breaker of a part", 3, true}, {"deblocker", 4, false},           {"multi", 5, false},
        {"part of a multi", 6, false},  {"unknown, with a map", 7, false},
    };
    for (const auto &k : kinds) {
        for (const uint64_t bytes : kSizes) {
            for (const IODirection dir : {kIODirectionIn, kIODirectionOut}) {
                char name[96];
                std::snprintf(name, sizeof(name), "%s, %llu bytes, %s", k.name,
                              static_cast<unsigned long long>(bytes),
                              dir == kIODirectionIn ? "read" : "write");
                g_case = name;
                std::memset(g_ram, 0xA5, sizeof(g_ram));
                Descriptor a = general(dir, bytes + 2u * kSkip, kPhysBase, 65536u);
                Descriptor b = general(dir, bytes + 2u * kSkip, kPhysBase + (32ULL << 20), 16384u);
                Descriptor part = wrap(Type::Sub, {&a}, kSkip, bytes + kSkip);
                Descriptor multi = wrap(Type::Multi, {&part, &b}, 0u, part.length + b.length);
                Descriptor d = general(dir, bytes, kPhysBase, 65536u);
                if (k.kind == 1) d = wrap(Type::Sub, {&a}, kSkip, bytes);
                if (k.kind == 2) d = wrap(Type::Breaker, {&a}, kSkip, bytes);
                if (k.kind == 3) d = wrap(Type::Breaker, {&part}, kSkip, bytes);
                if (k.kind == 4) d = wrap(Type::Deblocker, {&a}, 0u, bytes);
                if (k.kind == 5) d = wrap(Type::Multi, {&part, &b}, 0u, bytes);
                if (k.kind == 6) d = wrap(Type::Sub, {&multi}, kSkip, bytes);
                if (k.kind == 7) d = wrap(Type::Unknown, {&a}, 0u, bytes);
                for (uint64_t i = 0; i < disk_bytes; ++i)
                    disk[i] = pattern(i, 0u);
                std::vector<uint8_t> data(bytes);
                for (uint64_t i = 0; i < bytes; ++i)
                    data[i] = pattern(i, 0x5Au);
                if (dir == kIODirectionOut) copy(&d, 0u, data.data(), bytes, true);
                g_panics = g_unknown_calls = 0;
                const uint64_t block = 8u;
                bool direct = false;
                CHECK(request(d.md(), block, bytes, direct) == bytes);
                CHECK(g_panics == 0);
                CHECK(g_unknown_calls == 0);
                CHECK(g_maps == 0 && g_buffers == 0);
                CHECK(direct == k.direct);
                const uint8_t *moved = disk + block * 512u;
                if (dir == kIODirectionIn) {
                    copy(&d, 0u, data.data(), bytes, false);
                } else {
                    CHECK(disk[block * 512u - 1u] == pattern(block * 512u - 1u, 0u));
                    CHECK(disk[block * 512u + bytes] == pattern(block * 512u + bytes, 0u));
                }
                CHECK(!std::memcmp(moved, data.data(), bytes));
            }
        }
    }
}

} // namespace fake
