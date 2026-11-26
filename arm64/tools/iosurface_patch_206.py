"""Candidate-local IOSurface ABI upgrade for installed macOS Big Sur 20G165."""

def patch_iosurface_source(src: str) -> str:
    # 1. Expand limits for modern GUI/video clients
    old_limits = """static constexpr uint32_t maxDimension = 8192;
static constexpr uint32_t maxSurfaceBytes = 64 * 1024 * 1024;
static constexpr uint64_t maxClientBytes = 128 * 1024 * 1024;"""
    new_limits = """static constexpr uint32_t maxDimension = 16384;
static constexpr uint32_t maxSurfaceBytes = 128 * 1024 * 1024;
static constexpr uint64_t maxClientBytes = 256 * 1024 * 1024;"""
    assert src.count(old_limits) == 1, "limits block not found"
    src = src.replace(old_limits, new_limits, 1)

    # 2. SurfacePlaneInfo + SurfaceInfo multi-plane array at +0x60 (32 * 0x78 = 0xf00)
    old_sinfo = """    uint32_t seed;
    uint8_t remaining[0xf60 - 0x4c];
};"""
    new_sinfo = """    uint32_t seed;
    uint8_t reservedAfterSeed[0x60 - 0x4c];
    struct PlaneInfo {
        uint32_t width;
        uint32_t height;
        uint32_t base;
        uint32_t offset;
        uint32_t bytesPerRow;
        uint32_t size;
        uint16_t bytesPerElement;
        uint8_t elementWidth;
        uint8_t elementHeight;
        uint8_t remaining[0x78 - 0x1c];
    } planes[32];
};
static_assert(sizeof(SurfaceInfo::PlaneInfo) == 0x78, "Big Sur IOSurface plane info");
static_assert(__builtin_offsetof(SurfaceInfo, planes) == 0x60, "Big Sur IOSurface planes offset");"""
    assert src.count(old_sinfo) == 1, "SurfaceInfo remaining block not found"
    src = src.replace(old_sinfo, new_sinfo, 1)

    # 3. SurfaceState: add maxPropertySize @ +0x20 and stateInitialized @ +0x24
    old_sstate = """    uint32_t propertiesSeed;
    uint32_t ycbcrMatrix;
    uint8_t reserved3[0x30 - 0x20];
    uint8_t bulk[0x68];
};"""
    new_sstate = """    uint32_t propertiesSeed;
    uint32_t ycbcrMatrix;
    uint32_t maxPropertySize;
    uint8_t stateInitialized;
    uint8_t reserved3[0x30 - 0x25];
    uint8_t bulk[0x68];
};
static_assert(__builtin_offsetof(SurfaceState, maxPropertySize) == 0x20, "max property size");
static_assert(__builtin_offsetof(SurfaceState, stateInitialized) == 0x24, "state initialized");"""
    assert src.count(old_sstate) == 1, "SurfaceState block not found"
    src = src.replace(old_sstate, new_sstate, 1)

    # 4. RavynSurface::isGlobal
    old_field = "    SurfaceInfo info;\n};"
    new_field = "    SurfaceInfo info;\n    bool isGlobal;\n};"
    assert src.count(old_field) == 1, "RavynSurface info field not found"
    src = src.replace(old_field, new_field, 1)

    # 5. Declare getValue(IOExternalMethodArguments *args) on IOSurfaceRavynUserClient
    old_decl = "    IOReturn setValue(const IOExternalMethodArguments *args);\n    IOReturn removeValue(const IOExternalMethodArguments *args);"
    new_decl = "    IOReturn setValue(const IOExternalMethodArguments *args);\n    IOReturn getValue(IOExternalMethodArguments *args);\n    IOReturn removeValue(const IOExternalMethodArguments *args);"
    assert src.count(old_decl) == 1, "setValue/removeValue decl not found"
    src = src.replace(old_decl, new_decl, 1)

    # 6. Replace RavynSurface::allocate with full multi-plane + CreationProperties + maxPropertySize
    old_alloc_start = "bool RavynSurface::allocate(OSDictionary *properties)\n{"
    old_alloc_end = "    return true;\n}\n\nvoid RavynSurface::free()"
    i0 = src.index(old_alloc_start)
    i1 = src.index(old_alloc_end) + len("    return true;\n}")
    new_alloc = r"""static bool readPixelFormat(OSDictionary *properties, const char *key, uint32_t &value)
{
    OSObject *object = properties->getObject(key);
    if (!object)
        return true;
    if (auto number = OSDynamicCast(OSNumber, object)) {
        if (number->unsigned64BitValue() > UINT32_MAX)
            return false;
        value = number->unsigned32BitValue();
        return true;
    }
    if (auto str = OSDynamicCast(OSString, object)) {
        const char *s = str->getCStringNoCopy();
        if (!s || str->getLength() != 4)
            return false;
        value = (uint32_t(uint8_t(s[0])) << 24) |
                (uint32_t(uint8_t(s[1])) << 16) |
                (uint32_t(uint8_t(s[2])) << 8) |
                uint32_t(uint8_t(s[3]));
        return true;
    }
    return false;
}

static uint32_t inferBytesPerElement(uint32_t format, unsigned planeIndex, unsigned planeCount)
{
    if (planeCount >= 2) {
        switch (format) {
        case 0x34323076U: case 0x34323066U: // '420v', '420f'
        case 0x79343230U: case 0x66343230U: // 'y420', 'f420'
        case 0x34323276U: case 0x34323266U: // '422v', '422f'
        case 0x34343476U: case 0x34343466U: // '444v', '444f'
            return planeIndex == 0 ? 1 : 2;
        case 0x78343230U: case 0x78663230U: // 'x420', 'xf20'
        case 0x70343230U: case 0x70663230U: // 'p420', 'pf20'
        case 0x78343232U: case 0x78663232U: // 'x422', 'xf22'
        case 0x78343434U: case 0x78663434U: // 'x444', 'xf44'
            return planeIndex == 0 ? 2 : 4;
        default:
            return 1;
        }
    }
    switch (format) {
    case 0x42475241U: case 0x52474241U: case 0x41524742U: case 0x41424752U: // BGRA/RGBA/ARGB/ABGR
    case 0x42475258U: case 0x52474258U: case 0x58524742U: case 0x58424752U: // BGRX/RGBX
    case 0x6c313072U: case 0x5231306bU: case 0x77333072U: case 0x62336138U: // 10-bit RGB
    case 0x00000020U: // kCVPixelFormatType_32ARGB
        return 4;
    case 0x52476841U: case 0x62363461U: // RGhA, b64a
        return 8;
    case 0x52476641U: // RGfA
        return 16;
    case 0x00000018U: // 24RGB
        return 3;
    case 0x4c303038U: case 0x41303038U: case 0x00000008U: // L008, A008, 8-bit
        return 1;
    case 0x4c303130U: case 0x4c303136U: case 0x00000010U: // L010, L016, 16-bit
    case 0x4c353535U: case 0x4c353635U: case 0x52353635U:
        return 2;
    case 0x32767579U: case 0x79757673U: // 2vuy, yuvs
        return 4;
    default:
        return 0;
    }
}

bool RavynSurface::allocate(OSDictionary *properties)
{
    if (!OSObject::init())
        return false;
    uint32_t width = 0, height = 0, bytesPerElement = 0, row = 0, alloc = 0, format = 0;
    uint32_t offset = 0, cacheMode = 0;
    uint32_t elementWidth = 1, elementHeight = 1;
    isGlobal = (properties->getObject("IOSurfaceIsGlobal") == kOSBooleanTrue);
    if (properties->getObject("IOSurfaceAddress") ||
        properties->getObject("IOSurfaceAddressRanges") ||
        properties->getObject("IOSurfaceSuperbuffer") ||
        !readNumber(properties, "IOSurfaceOffset", offset) || offset != 0 ||
        !readNumber(properties, "IOSurfaceWidth", width) ||
        !readNumber(properties, "IOSurfaceHeight", height) ||
        !readNumber(properties, "IOSurfaceBytesPerElement", bytesPerElement) ||
        !readNumber(properties, "IOSurfaceElementWidth", elementWidth) ||
        !readNumber(properties, "IOSurfaceElementHeight", elementHeight) ||
        !readNumber(properties, "IOSurfaceBytesPerRow", row) ||
        !readNumber(properties, "IOSurfaceAllocSize", alloc) ||
        !readNumber(properties, "IOSurfaceCacheMode", cacheMode) ||
        !readPixelFormat(properties, "IOSurfacePixelFormat", format))
        return false;

    if (elementWidth < 1 || elementWidth > 8 || elementHeight < 1 || elementHeight > 8)
        return false;

    uint32_t planeCount = 0;
    SurfaceInfo::PlaneInfo parsedPlanes[8];
    bzero(parsedPlanes, sizeof(parsedPlanes));

    if (OSObject *planeObj = properties->getObject("IOSurfacePlaneInfo")) {
        auto planes = OSDynamicCast(OSArray, planeObj);
        if (!planes || planes->getCount() == 0 || planes->getCount() > 8)
            return false;
        planeCount = planes->getCount();
        uint64_t cursor = 0;
        for (uint32_t i = 0; i < planeCount; ++i) {
            auto pd = OSDynamicCast(OSDictionary, planes->getObject(i));
            if (!pd)
                return false;
            uint32_t pw = 0, ph = 0, pbpe = 0, prow = 0, psize = 0, poff = 0, pbase = 0;
            uint32_t pew = 1, peh = 1;
            if (!readNumber(pd, "IOSurfacePlaneWidth", pw) ||
                !readNumber(pd, "IOSurfacePlaneHeight", ph) ||
                !readNumber(pd, "IOSurfacePlaneBytesPerElement", pbpe) ||
                !readNumber(pd, "IOSurfacePlaneElementWidth", pew) ||
                !readNumber(pd, "IOSurfacePlaneElementHeight", peh) ||
                !readNumber(pd, "IOSurfacePlaneBytesPerRow", prow) ||
                !readNumber(pd, "IOSurfacePlaneSize", psize) ||
                !readNumber(pd, "IOSurfacePlaneOffset", poff) ||
                !readNumber(pd, "IOSurfacePlaneBase", pbase))
                return false;
            if (!pw || !ph || pw > maxDimension || ph > maxDimension ||
                pew < 1 || pew > 8 || peh < 1 || peh > 8)
                return false;
            if (!pbpe)
                pbpe = inferBytesPerElement(format, i, planeCount);
            if (!pbpe && i == 0 && bytesPerElement)
                pbpe = bytesPerElement;
            if (!pbpe || pbpe > 16)
                return false;
            uint64_t elemsPerRow = (uint64_t(pw) + pew - 1) / pew;
            uint64_t minRow = elemsPerRow * pbpe;
            if (!prow && minRow <= maxSurfaceBytes)
                prow = uint32_t((minRow + rowAlignment - 1) & ~(rowAlignment - 1));
            uint64_t elemRows = (uint64_t(ph) + peh - 1) / peh;
            uint64_t minSize = uint64_t(prow) * elemRows;
            if (prow < minRow || minSize > maxSurfaceBytes)
                return false;
            if (!psize)
                psize = uint32_t(minSize);
            if (psize < minSize || psize > maxSurfaceBytes)
                return false;
            bool hasOffset = (pd->getObject("IOSurfacePlaneOffset") != nullptr);
            if (!hasOffset && i > 0) {
                uint64_t aligned = (cursor + 4095ULL) & ~4095ULL;
                if (aligned > maxSurfaceBytes)
                    return false;
                poff = uint32_t(aligned);
            }
            uint64_t planeEnd = uint64_t(poff) + psize;
            if (planeEnd > maxSurfaceBytes)
                return false;
            if (planeEnd > cursor)
                cursor = planeEnd;
            parsedPlanes[i].width = pw;
            parsedPlanes[i].height = ph;
            parsedPlanes[i].base = pbase;
            parsedPlanes[i].offset = poff;
            parsedPlanes[i].bytesPerRow = prow;
            parsedPlanes[i].size = psize;
            parsedPlanes[i].bytesPerElement = uint16_t(pbpe);
            parsedPlanes[i].elementWidth = uint8_t(pew);
            parsedPlanes[i].elementHeight = uint8_t(peh);
        }
        if (!width) width = parsedPlanes[0].width;
        if (!height) height = parsedPlanes[0].height;
        if (!bytesPerElement) bytesPerElement = parsedPlanes[0].bytesPerElement;
        if (!row) row = parsedPlanes[0].bytesPerRow;
        if (alloc && alloc < cursor)
            return false;
        if (!alloc)
            alloc = uint32_t(cursor);
        if (alloc > maxSurfaceBytes)
            return false;
    } else {
        if (!bytesPerElement && format)
            bytesPerElement = inferBytesPerElement(format, 0, 1);
        // A few framework clients request a raw byte buffer using allocation size alone.
        if (!width && !height && alloc) {
            width = alloc;
            height = 1;
            bytesPerElement = 1;
        } else if (width > maxDimension || height > maxDimension) {
            return false;
        }
        if (!width || !height || !bytesPerElement || bytesPerElement > 16)
            return false;

        const uint64_t elemsPerRow = (uint64_t(width) + elementWidth - 1) / elementWidth;
        const uint64_t minimumRow = elemsPerRow * bytesPerElement;
        if (!row && minimumRow <= maxSurfaceBytes)
            row = uint32_t((minimumRow + rowAlignment - 1) & ~(rowAlignment - 1));
        const uint64_t elemRows = (uint64_t(height) + elementHeight - 1) / elementHeight;
        const uint64_t required = uint64_t(row) * elemRows;
        if (row < minimumRow || required > maxSurfaceBytes || (alloc && alloc < required))
            return false;
        if (!alloc)
            alloc = uint32_t(required);
        if (alloc > maxSurfaceBytes)
            return false;
    }

    const uint32_t mapped = (alloc + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    pixels = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut | kIOMemoryPageable |
                                                  kIOMemoryKernelUserShared, mapped, PAGE_SIZE);
    stateMemory = IOBufferMemoryDescriptor::withOptions(kIOMemoryKernelUserShared, PAGE_SIZE, PAGE_SIZE);
    clientMemory = IOBufferMemoryDescriptor::withOptions(kIOMemoryKernelUserShared, PAGE_SIZE, PAGE_SIZE);
    attachments = OSDictionary::withCapacity(8);
    metadataLock = IOLockAlloc();
    if (!pixels || !stateMemory || !clientMemory || !attachments || !metadataLock)
        return false;
    state = static_cast<SurfaceState *>(stateMemory->getBytesNoCopy());
    if (!state)
        return false;
    bzero(state, PAGE_SIZE);
    bzero(clientMemory->getBytesNoCopy(), PAGE_SIZE);
    // Match real Big Sur IOSurfaceRoot::alloc_surface_shared + IOSurface::init
    state->propertiesSeed = 1;
    state->maxPropertySize = 4096;
    state->stateInitialized = 1;
    if (auto creationCopy = OSDictionary::withDictionary(properties)) {
        attachments->setObject("CreationProperties", creationCopy);
        creationCopy->release();
    }
    if (OSObject *surfName = properties->getObject("IOSurfaceName"))
        attachments->setObject("IOSurfaceName", surfName);

    info = {};
    info.id = __atomic_add_fetch(&nextSurfaceID, 1, __ATOMIC_RELAXED);
    if (!info.id)
        return false;
    info.width = width;
    info.height = height;
    info.bytesPerElement = uint16_t(bytesPerElement);
    info.elementWidth = uint8_t(elementWidth);
    info.elementHeight = uint8_t(elementHeight);
    info.bytesPerRow = row;
    info.pixelFormat = format;
    info.cacheMode = cacheMode;
    info.allocationSize = alloc;
    info.mappedLength = mapped;
    info.planeCount = planeCount;
    for (uint32_t i = 0; i < planeCount; ++i)
        info.planes[i] = parsedPlanes[i];
    return true;
}"""
    src = src[:i0] + new_alloc + src[i1:]

    # 7. Unconditional rejected-properties XML trace (remove #if DEBUG || DEVELOPMENT + boot-arg)
    old_trace = """#if DEBUG || DEVELOPMENT
    int trace = 0;
    static unsigned rejectedProperties;
    if (ret != kIOReturnSuccess && properties &&
        PE_parse_boot_argn("ravyn_recovery_surface_trace", &trace, sizeof(trace)) && trace == 1 &&
        __atomic_fetch_add(&rejectedProperties, 1, __ATOMIC_RELAXED) < 8) {
        auto xml = OSSerialize::withCapacity(2048);
        if (xml) {
            if (properties->serialize(xml))
                IOLog("RAVYN-IOSURFACE rejected properties: %.4096s\\n", xml->text());
            xml->release();
        }
    }
#endif"""
    new_trace = """    static unsigned rejectedProperties;
    if (ret != kIOReturnSuccess &&
        __atomic_fetch_add(&rejectedProperties, 1, __ATOMIC_RELAXED) < 16) {
        if (properties) {
            auto xml = OSSerialize::withCapacity(2048);
            if (xml) {
                if (properties->serialize(xml))
                    IOLog("RAVYN-IOSURFACE rejected properties: %.4096s\\n", xml->text());
                xml->release();
            }
        } else {
            IOLog("RAVYN-IOSURFACE create unserialize failed len=%zu\\n", length);
        }
    }"""
    assert src.count(old_trace) == 1, "rejected properties trace block not found"
    src = src.replace(old_trace, new_trace, 1)

    # 8. Update setValue: odd propertiesSeed + maxPropertySize update + higher key cap
    old_setval = """            if (changed && updated->getCount() <= 64 && serialized &&
                updated->serialize(serialized) && serialized->getLength() <= 65536) {
                auto old = surface->attachments;
                surface->attachments = updated;
                updated = nullptr;
                old->release();
                uint32_t seed = __atomic_add_fetch(&surface->state->propertiesSeed, 1, __ATOMIC_RELEASE);
                *static_cast<uint32_t *>(args->structureOutput) = seed;
                ret = kIOReturnSuccess;
            }"""
    new_setval = """            if (changed && updated->getCount() <= 128 && serialized &&
                updated->serialize(serialized) && serialized->getLength() <= 65536) {
                auto old = surface->attachments;
                surface->attachments = updated;
                updated = nullptr;
                old->release();
                uint32_t slen = serialized->getLength();
                if (slen > __atomic_load_n(&surface->state->maxPropertySize, __ATOMIC_ACQUIRE))
                    __atomic_store_n(&surface->state->maxPropertySize, slen, __ATOMIC_RELEASE);
                uint32_t cur = __atomic_load_n(&surface->state->propertiesSeed, __ATOMIC_ACQUIRE);
                uint32_t seed = (cur + 2U) | 1U;
                __atomic_store_n(&surface->state->propertiesSeed, seed, __ATOMIC_RELEASE);
                *static_cast<uint32_t *>(args->structureOutput) = seed;
                ret = kIOReturnSuccess;
            }"""
    assert src.count(old_setval) == 1, "setValue update block not found"
    src = src.replace(old_setval, new_setval, 1)

    # 9. Add getValue(IOExternalMethodArguments *args) right before removeValue + odd seed in removeValue
    old_rem = "IOReturn IOSurfaceRavynUserClient::removeValue(const IOExternalMethodArguments *args)\n{"
    get_val_impl = r"""IOReturn IOSurfaceRavynUserClient::getValue(IOExternalMethodArguments *args)
{
    auto inDesc = args->structureInputDescriptor;
    const size_t length = inDesc ? inDesc->getLength() : args->structureInputSize;
    if (length < 9 || length > 65536)
        return kIOReturnBadArgument;
    char *copied = nullptr;
    const char *bytes = static_cast<const char *>(args->structureInput);
    if (inDesc) {
        copied = static_cast<char *>(IOMalloc(length));
        if (!copied)
            return kIOReturnNoMemory;
        IOReturn ret = readStructureInput(inDesc, copied, length);
        if (ret != kIOReturnSuccess) {
            IOFree(copied, length);
            return ret;
        }
        bytes = copied;
    }
    if (!bytes || bytes[length - 1] != '\0') {
        if (copied)
            IOFree(copied, length);
        return kIOReturnBadArgument;
    }
    uint32_t id = 0;
    bcopy(bytes, &id, sizeof(id));
    const char *key = bytes + 8;
    auto mapping = find(id);
    if (!mapping) {
        if (copied)
            IOFree(copied, length);
        return kIOReturnNotFound;
    }
    auto surface = mapping->surface;
    OSSerialize *serialized = nullptr;
    uint32_t seed = 0;
    bool hasObject = false;
    bool serOk = false;

    IOLockLock(surface->metadataLock);
    seed = __atomic_load_n(&surface->state->propertiesSeed, __ATOMIC_ACQUIRE);
    OSObject *target = key[0] ? surface->attachments->getObject(key) : surface->attachments;
    if (target) {
        hasObject = true;
        serialized = OSSerialize::binaryWithCapacity(256);
        if (serialized)
            serOk = target->serialize(serialized);
    }
    IOLockUnlock(surface->metadataLock);

    if (copied)
        IOFree(copied, length);

    auto outDesc = args->structureOutputDescriptor;
    const size_t outCap = outDesc ? args->structureOutputDescriptorSize : args->structureOutputSize;
    auto setOutSize = [&](uint32_t sz) {
        if (outDesc)
            args->structureOutputDescriptorSize = sz;
        else
            args->structureOutputSize = sz;
    };

    if (!hasObject) {
        setOutSize(0);
        return kIOReturnSuccess;
    }
    if (!serialized || !serOk) {
        if (serialized)
            serialized->release();
        return kIOReturnNoMemory;
    }
    const uint32_t slen = serialized->getLength();
    if (slen > __atomic_load_n(&surface->state->maxPropertySize, __ATOMIC_ACQUIRE))
        __atomic_store_n(&surface->state->maxPropertySize, slen, __ATOMIC_RELEASE);
    const size_t needed = 8 + size_t(slen);
    if (needed > outCap) {
        serialized->release();
        return iokit_common_err(0x2db);
    }
    uint32_t hdr[2] = { 0, seed };
    IOReturn ret = kIOReturnSuccess;
    if (outDesc) {
        ret = outDesc->prepare(kIODirectionIn);
        if (ret == kIOReturnSuccess) {
            IOByteCount w0 = outDesc->writeBytes(0, hdr, sizeof(hdr));
            IOByteCount w1 = (w0 == sizeof(hdr)) ? outDesc->writeBytes(sizeof(hdr), serialized->text(), slen) : 0;
            outDesc->complete(kIODirectionIn);
            if (w0 != sizeof(hdr) || w1 != slen)
                ret = kIOReturnVMError;
        }
    } else if (args->structureOutput) {
        bcopy(hdr, args->structureOutput, sizeof(hdr));
        bcopy(serialized->text(), static_cast<uint8_t *>(args->structureOutput) + sizeof(hdr), slen);
    } else {
        ret = kIOReturnBadArgument;
    }
    serialized->release();
    if (ret == kIOReturnSuccess)
        setOutSize(uint32_t(needed));
    static unsigned getValLogs;
    if (__atomic_fetch_add(&getValLogs, 1, __ATOMIC_RELAXED) < 12)
        IOLog("RAVYN-IOSURFACE getValue id=%u ool=%d needed=%zu cap=%zu seed=%u ret=0x%x\n",
              id, outDesc ? 1 : 0, needed, outCap, seed, ret);
    return ret;
}

"""
    assert src.count(old_rem) == 1, "removeValue def not found"
    src = src.replace(old_rem, get_val_impl + old_rem, 1)

    old_rem_seed = """            uint32_t seed = changed ?
                __atomic_add_fetch(&surface->state->propertiesSeed, 1, __ATOMIC_RELEASE) :
                __atomic_load_n(&surface->state->propertiesSeed, __ATOMIC_ACQUIRE);"""
    new_rem_seed = """            uint32_t cur = __atomic_load_n(&surface->state->propertiesSeed, __ATOMIC_ACQUIRE);
            uint32_t seed = cur;
            if (changed) {
                seed = (cur + 2U) | 1U;
                __atomic_store_n(&surface->state->propertiesSeed, seed, __ATOMIC_RELEASE);
            }"""
    assert src.count(old_rem_seed) == 1, "removeValue seed block not found"
    src = src.replace(old_rem_seed, new_rem_seed, 1)

    # 10. Update methods table + allow variable structureOutputDescriptor in externalMethod
    old_methods = """        {5, 2, 0, 0, 0},
        {9, 0, kIOUCVariableStructureSize, 0, sizeof(uint32_t)},
        {11, 0, kIOUCVariableStructureSize, 0, sizeof(uint32_t)},
        {27, 0, 0x80, 0, 0},"""
    new_methods = """        {5, 2, 0, 0, 0},
        {8, 1, 0, 1, 0},
        {9, 0, kIOUCVariableStructureSize, 0, sizeof(uint32_t)},
        {10, 0, kIOUCVariableStructureSize, 0, kIOUCVariableStructureSize},
        {11, 0, kIOUCVariableStructureSize, 0, sizeof(uint32_t)},
        {20, 2, 0, 1, 0},
        {21, 4, 0, 0, 0},
        {23, 1, 0, 1, 0},
        {25, 1, 0, 1, 0},
        {27, 0, 0x80, 0, 0},
        {29, 2, 0, 0, 0},"""
    assert src.count(old_methods) == 1, "methods table block not found"
    src = src.replace(old_methods, new_methods, 1)

    old_outcheck = """            args->scalarOutputCount != method[3] ||
            args->structureOutputDescriptor || args->structureOutputSize != method[4] ||"""
    new_outcheck = """            args->scalarOutputCount != method[3] ||
            (method[4] != kIOUCVariableStructureSize && (args->structureOutputDescriptor ||
                                                       args->structureOutputSize != method[4])) ||"""
    assert src.count(old_outcheck) == 1, "externalMethod output check not found"
    src = src.replace(old_outcheck, new_outcheck, 1)

    # 11. Route selector 10 + global lookup for selector 4 + selectors 8/20/21/23/25/29
    old_disp_9 = """    if (selector == 9)
        return setValue(args);
    if (selector == 11)
        return removeValue(args);"""
    new_disp_9 = """    if (selector == 9)
        return setValue(args);
    if (selector == 10)
        return getValue(args);
    if (selector == 11)
        return removeValue(args);"""
    assert src.count(old_disp_9) == 1, "dispatch sel 9/11 block not found"
    src = src.replace(old_disp_9, new_disp_9, 1)

    old_lookup = """    auto mapping = find(id, &index);
    if (!mapping)
        return kIOReturnNotFound;"""
    new_lookup = """    auto mapping = find(id, &index);
    if (!mapping && selector == 4 && id && id <= UINT32_MAX) {
        RavynSurface *found = nullptr;
        IOLockLock(surfaceRegistryLock);
        for (auto cur = surfaceRegistry; cur; cur = cur->registryNext) {
            if (cur->surface && cur->surface->info.id == id && cur->surface->isGlobal) {
                found = cur->surface;
                found->retain();
                break;
            }
        }
        IOLockUnlock(surfaceRegistryLock);
        if (found) {
            IOReturn ins = insert(found, result);
            found->release();
            return ins;
        }
    }
    if (!mapping)
        return kIOReturnNotFound;"""
    assert src.count(old_lookup) == 1, "dispatch find(id) block not found"
    src = src.replace(old_lookup, new_lookup, 1)

    old_case5 = """    case 5:
        if (args->scalarInput[1] > UINT32_MAX)
            return kIOReturnBadArgument;
        IOLockLock(surface->metadataLock);
        surface->state->bulk[0x3a] = uint8_t(args->scalarInput[1]);
        __atomic_store_n(&surface->state->ycbcrMatrix, uint32_t(args->scalarInput[1]), __ATOMIC_RELEASE);
        IOLockUnlock(surface->metadataLock);
        return kIOReturnSuccess;"""
    new_case5 = old_case5 + """
    case 8:
        args->scalarOutput[0] = __atomic_load_n(&surface->state->ycbcrMatrix, __ATOMIC_ACQUIRE);
        return kIOReturnSuccess;
    case 20:
        args->scalarOutput[0] = 0; // kIOSurfacePurgeableNonVolatile
        return kIOReturnSuccess;
    case 21:
    case 29:
        return kIOReturnSuccess;
    case 23:
    case 25:
        args->scalarOutput[0] = 0;
        return kIOReturnSuccess;"""
    assert src.count(old_case5) == 1, "case 5 block not found"
    src = src.replace(old_case5, new_case5, 1)

    # 12. Also log planeCount on create if multi-plane
    old_createlog = """    if (ret == kIOReturnSuccess)
        IOLog("RAVYN-IOSURFACE create id=%u %ux%u row=%u bytes=%u\\n",
              result->id, result->width, result->height, result->bytesPerRow, result->allocationSize);"""
    new_createlog = """    if (ret == kIOReturnSuccess)
        IOLog("RAVYN-IOSURFACE create id=%u %ux%u row=%u bytes=%u planes=%u fmt=0x%x\\n",
              result->id, result->width, result->height, result->bytesPerRow, result->allocationSize,
              result->planeCount, result->pixelFormat);"""
    assert src.count(old_createlog) == 1, "create log not found"
    src = src.replace(old_createlog, new_createlog, 1)

    return src


def add_allocation_diagnostics(src: str) -> str:
    """Explain rejected creates in a private diagnostic candidate."""
    signature = "bool RavynSurface::allocate(OSDictionary *properties)\n{\n"
    start = src.index(signature) + len(signature)
    end = src.index("\nvoid RavynSurface::free()", start)
    allocate = src[start:end].replace("return false;", "return reject(__LINE__);")
    assert allocate != src[start:end], "allocation failure sites missing"
    trace = r"""    auto reject = [](unsigned line) {
        static unsigned count;
        if (__atomic_fetch_add(&count, 1, __ATOMIC_RELAXED) < 16)
            IOLog("RAVYN-IOSURFACE allocation rejected source_line=%u\n", line);
        return false;
    };
"""
    src = src[:start] + trace + allocate + src[end:]
    single_log = r"""                if (properties->serialize(xml))
                    IOLog("RAVYN-IOSURFACE rejected properties: %.4096s\n", xml->text());"""
    chunk_log = r"""                if (properties->serialize(xml)) {
                    const size_t length = xml->getLength();
                    const size_t limit = length < 4096 ? length : 4096;
                    IOLog("RAVYN-IOSURFACE rejected properties len=%zu visible=%zu\n", length, limit);
                    for (size_t off = 0; off < limit; off += 160) {
                        const size_t count = limit - off < 160 ? limit - off : 160;
                        IOLog("RAVYN-IOSURFACE properties chunk=%zu %.*s\n",
                              off, static_cast<int>(count), xml->text() + off);
                    }
                }"""
    assert src.count(single_log) == 1, "rejected property logger missing"
    return src.replace(single_log, chunk_log, 1)
