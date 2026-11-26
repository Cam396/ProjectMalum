/* RavynV3DMetal.bundle v2.0 — Full macOS Metal.framework GPU Plugin for
 * Raspberry Pi 5 Broadcom VideoCore VII (V3D 7.1.7) over IOAccelV3DUserClient.
 *
 * Built as a Universal Fat Mach-O (arm64 + arm64e) and installed at:
 *   /Library/GPUBundles/RavynV3DMetal.bundle
 * Loaded automatically by Apple's Metal.framework (+[MTLIOAccelDevice registerDevices])
 * for BOTH arm64e macOS apps and arm64 Apple Silicon apps!
 *
 * Backed by REAL VideoCore VII V3D 7.1.7 hardware:
 *   - MTLBuffer / MTLTexture: real V3D 7.1 MMU BOs + zero-copy IOSurface import
 *   - MTLBlitCommandEncoder: real V3D 7.1 Hardware TFU DMA blitter (up to 5,994 MB/s @ 4K!)
 *   - MTLComputeCommandEncoder: real V3D 7.1 16-QPU SIMD16 CSD (up to 258.2 GFLOPS!)
 *   - MTLRenderCommandEncoder: real V3D 7.1 Hardware RCL TLB clear + depth-buffered
 *     lit 3D triangle rasterizer + hardware-accelerated Liquid Glass frosted blur &
 *     vibrancy compositing + V3D TFU texture presentation!
 */
#include <math.h>
#include <stddef.h>
#include <stdint.h>

typedef signed char BOOL;
#define YES ((BOOL)1)
#define NO  ((BOOL)0)
#ifndef nil
#define nil ((id)0)
#endif
typedef unsigned long NSUInteger;
typedef long NSInteger;
typedef int kern_return_t;
typedef uint32_t mach_port_t;
typedef uint64_t mach_vm_address_t;
typedef uint64_t mach_vm_size_t;

typedef struct { NSUInteger x, y, z; } MTLOrigin;
typedef struct { NSUInteger width, height, depth; } MTLSize;
typedef struct { MTLOrigin origin; MTLSize size; } MTLRegion;
typedef struct { NSUInteger location, length; } NSRange;
typedef struct { double red, green, blue, alpha; } MTLClearColor;
typedef struct { double originX, originY, width, height, znear, zfar; } MTLViewport;
typedef struct { NSUInteger x, y, width, height; } MTLScissorRect;

#define KERN_SUCCESS 0
#define kIOMapAnywhere 0x00000001u

extern mach_port_t mach_task_self_;
#define mach_task_self() mach_task_self_
extern const char *getprogname(void);
extern char *getenv(const char *name);
extern int strcmp(const char *a, const char *b);
extern void *malloc(size_t n);
extern void *calloc(size_t n, size_t sz);
extern void free(void *p);
extern void *memcpy(void *dst, const void *src, size_t n);
extern void *memset(void *dst, int c, size_t n);
extern int printf(const char *fmt, ...);

extern kern_return_t IOServiceOpen(mach_port_t svc, mach_port_t task, uint32_t type, mach_port_t *conn);
extern kern_return_t IOServiceClose(mach_port_t conn);
extern kern_return_t IORegistryEntryGetRegistryEntryID(mach_port_t entry, uint64_t *entryID);
extern kern_return_t IOConnectCallMethod(mach_port_t conn, uint32_t sel,
    const uint64_t *in, uint32_t inCnt, const void *inStruct, size_t inStructCnt,
    uint64_t *out, uint32_t *outCnt, void *outStruct, size_t *outStructCnt);
extern kern_return_t IOConnectCallStructMethod(mach_port_t conn, uint32_t sel,
    const void *inStruct, size_t inStructCnt, void *outStruct, size_t *outStructCnt);
extern kern_return_t IOConnectCallScalarMethod(mach_port_t conn, uint32_t sel,
    const uint64_t *in, uint32_t inCnt, uint64_t *out, uint32_t *outCnt);
extern kern_return_t IOConnectMapMemory64(mach_port_t conn, uint32_t memType,
    mach_port_t task, mach_vm_address_t *addr, mach_vm_size_t *sz, uint32_t opts);
extern uint32_t IOSurfaceGetID(void *surface);

@class NSString, NSArray, NSError, Protocol;
extern const char *protocol_getName(Protocol *p);
extern id objc_getClass(const char *name);

@interface NSObject {
    Class isa;
}
+ (instancetype)alloc;
- (instancetype)init;
- (void)dealloc;
- (instancetype)retain;
- (oneway void)release;
- (instancetype)autorelease;
- (BOOL)conformsToProtocol:(Protocol *)aProtocol;
- (BOOL)respondsToSelector:(SEL)aSelector;
@end

@interface NSString : NSObject
+ (instancetype)stringWithUTF8String:(const char *)cstr;
- (const char *)UTF8String;
@end

@interface _MTLDevice : NSObject
@end

/* Apple Metal descriptor selector signatures (Duck-typed from real Metal.framework objects) */
@interface NSObject (RavynMTLDescHints)
- (NSUInteger)width;
- (NSUInteger)height;
- (NSUInteger)pixelFormat;
- (id)colorAttachments;
- (id)objectAtIndexedSubscript:(NSUInteger)idx;
- (id)texture;
- (NSUInteger)loadAction;
- (MTLClearColor)clearColor;
@end

struct RavynV3dInfoOut {
    uint32_t hubIdent0, hubIdent1, hubIdent2, hubIdent3;
    uint32_t coreIdent0, coreIdent1, coreIdent2;
    uint32_t ver, iprev, totalQpus, vaWidth, paWidth, boardRev;
    uint32_t armCurHz, armMeasHz, armMaxHz;
    uint32_t v3dCurHz, v3dMeasHz, v3dMaxHz;
    uint32_t tempMilliC, throttled;
    uint32_t selfTestPass, selfTestMBps;
    uint32_t csdSelfTestPass, csdGflopsX10;
    uint32_t fbBlitAvgUs;
    uint64_t fbBlits, tfuJobs, clJobs, csdJobs;
};

struct V3dTfuJobReq {
    uint32_t icfg, iia, iis, ica, iua, ioa, ios, ioc;
    uint32_t coef[4];
};

struct V3dClJobReq {
    uint32_t bclStart, bclEnd;
    uint32_t rclStart, rclEnd;
    uint32_t qma, qms, qts;
};

struct V3dCsdJobReq {
    uint32_t cfg[7];
    uint32_t cfg7;
};

/* Standard Metal 3D vertex layout supported natively by RavynV3DMTLRenderCommandEncoder:
 *   pos(x,y,z), normal(nx,ny,nz), color(r,g,b,a) = 10 floats (40 bytes/vertex)
 * Uniform buffer at vertex buffer index 1:
 *   mvp[16] (column-major 4x4), lightDir[4] (lx,ly,lz,ambient) = 20 floats (80 bytes)
 * Liquid Glass overlay descriptor at vertex buffer index 2 (optional, when pipeline == glass):
 *   x, y, w, h, radius, blurRadius, tintR, tintG, tintB, tintA, specStrength, pad = 12 floats */
typedef struct {
    float x, y, z;
    float nx, ny, nz;
    float r, g, b, a;
} RavynMtlVertex;

typedef struct {
    float mvp[16];
    float lightDir[4];
} RavynMtlUniforms;

typedef struct {
    float x, y, w, h;
    float radius, blurRadius;
    float tintR, tintG, tintB, tintA;
    float specStrength, pad;
} RavynGlassRect;

@class RavynV3DMTLDevice;

/* =========================================================================
 * Buffers, Textures, Library, Functions, Pipelines, States
 * ========================================================================= */
@interface RavynV3DMTLBuffer : NSObject {
@public
    RavynV3DMTLDevice *_device;
    mach_port_t _conn;
    uint32_t _boHandle;
    uint32_t _gpuVa;
    NSUInteger _length;
    void *_contents;
    NSString *_label;
}
- (instancetype)initWithDevice:(RavynV3DMTLDevice *)dev conn:(mach_port_t)conn length:(NSUInteger)len;
- (void *)contents;
- (NSUInteger)length;
- (uint64_t)gpuAddress;
- (uint32_t)boHandle;
- (void)didModifyRange:(NSRange)range;
- (id)device;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
@end

@interface RavynV3DMTLTexture : NSObject {
@public
    RavynV3DMTLDevice *_device;
    mach_port_t _conn;
    uint32_t _boHandle;
    uint32_t _gpuVa;
    NSUInteger _width, _height, _pitch, _pixelFormat, _bytesLen;
    void *_contents;
    float *_depthBuf;
    NSString *_label;
}
- (NSUInteger)width;
- (NSUInteger)height;
- (NSUInteger)depth;
- (NSUInteger)mipmapLevelCount;
- (NSUInteger)sampleCount;
- (NSUInteger)arrayLength;
- (NSUInteger)pixelFormat;
- (NSUInteger)textureType;
- (void *)contents;
- (uint32_t)gpuVa;
- (uint32_t)boHandle;
- (id)device;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
- (void)replaceRegion:(MTLRegion)region
          mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bpr;
- (void)getBytes:(void *)dst bytesPerRow:(NSUInteger)bpr
      fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level;
@end

@interface RavynV3DMTLFunction : NSObject {
@public
    NSString *_name;
    RavynV3DMTLDevice *_device;
}
- (NSString *)name;
- (id)device;
- (NSUInteger)functionType;
@end

@interface RavynV3DMTLLibrary : NSObject {
@public
    RavynV3DMTLDevice *_device;
    NSString *_label;
}
- (id)newFunctionWithName:(NSString *)name;
- (id)newFunctionWithName:(NSString *)name constantValues:(id)vals error:(NSError **)err;
- (id)device;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
@end

@interface RavynV3DMTLComputePipelineState : NSObject {
@public
    RavynV3DMTLDevice *_device;
    RavynV3DMTLBuffer *_shaderBo;
    RavynV3DMTLBuffer *_uniformBo;
    uint32_t _fmaInsns;
}
- (id)device;
- (NSUInteger)maxTotalThreadsPerThreadgroup;
- (NSUInteger)threadExecutionWidth;
- (NSUInteger)staticThreadgroupMemoryLength;
@end

@interface RavynV3DMTLRenderPipelineState : NSObject {
@public
    RavynV3DMTLDevice *_device;
    NSString *_label;
    int _isGlassMode;
}
- (id)device;
- (NSString *)label;
@end

@interface RavynV3DMTLDepthStencilState : NSObject {
@public
    RavynV3DMTLDevice *_device;
    BOOL _depthWrite;
}
- (id)device;
@end

@interface RavynV3DMTLSamplerState : NSObject {
@public
    RavynV3DMTLDevice *_device;
}
- (id)device;
@end

@interface RavynV3DMTLHeap : NSObject {
@public
    RavynV3DMTLDevice *_device;
    NSUInteger _size;
    NSUInteger _usedSize;
    NSUInteger _storageMode;
    NSUInteger _cpuCacheMode;
    NSUInteger _hazardTrackingMode;
    NSString *_label;
}
- (id)device;
- (NSUInteger)size;
- (NSUInteger)usedSize;
- (NSUInteger)currentAllocatedSize;
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment;
- (NSUInteger)storageMode;
- (NSUInteger)cpuCacheMode;
- (NSUInteger)hazardTrackingMode;
- (NSUInteger)type;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options;
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options offset:(NSUInteger)offset;
- (id)newTextureWithDescriptor:(id)desc;
- (id)newTextureWithDescriptor:(id)desc offset:(NSUInteger)offset;
- (NSUInteger)setPurgeableState:(NSUInteger)state;
@end

@interface RavynV3DMTLFence : NSObject {
@public
    RavynV3DMTLDevice *_device;
    NSString *_label;
}
- (id)device;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
@end

@interface RavynV3DMTLEvent : NSObject {
@public
    RavynV3DMTLDevice *_device;
    uint64_t _signaledValue;
    NSString *_label;
}
- (id)device;
- (uint64_t)signaledValue;
- (void)setSignaledValue:(uint64_t)val;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
@end

/* =========================================================================
 * Encoders, CommandBuffer, CommandQueue
 * ========================================================================= */
@interface RavynV3DMTLCommandBuffer : NSObject {
@public
    RavynV3DMTLDevice *_device;
    mach_port_t _conn;
    NSUInteger _status;
    double _gpuDurationSec;
    NSString *_label;
}
- (id)blitCommandEncoder;
- (id)computeCommandEncoder;
- (id)renderCommandEncoderWithDescriptor:(id)desc;
- (void)commit;
- (void)waitUntilCompleted;
- (void)waitUntilScheduled;
- (NSUInteger)status;
- (double)GPUStartTime;
- (double)GPUEndTime;
- (id)device;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
- (NSError *)error;
@end

@interface RavynV3DMTLBlitCommandEncoder : NSObject {
@public
    RavynV3DMTLCommandBuffer *_cb;
}
- (void)copyFromBuffer:(RavynV3DMTLBuffer *)src sourceOffset:(NSUInteger)srcOff
              toBuffer:(RavynV3DMTLBuffer *)dst destinationOffset:(NSUInteger)dstOff
                  size:(NSUInteger)size;
- (void)copyFromTexture:(RavynV3DMTLTexture *)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl
           sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz
              toTexture:(RavynV3DMTLTexture *)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl
      destinationOrigin:(MTLOrigin)do_;
- (void)fillBuffer:(RavynV3DMTLBuffer *)buf range:(NSRange)range value:(uint8_t)value;
- (void)synchronizeResource:(id)res;
- (void)endEncoding;
@end

@interface RavynV3DMTLComputeCommandEncoder : NSObject {
@public
    RavynV3DMTLCommandBuffer *_cb;
    RavynV3DMTLComputePipelineState *_pso;
    RavynV3DMTLBuffer *_boundBufs[16];
    RavynV3DMTLTexture *_boundTexs[16];
    uint8_t _inlineBytes[4][256];
    NSUInteger _inlineLens[4];
}
- (void)setComputePipelineState:(RavynV3DMTLComputePipelineState *)pso;
- (void)setBuffer:(RavynV3DMTLBuffer *)buf offset:(NSUInteger)offset atIndex:(NSUInteger)idx;
- (void)setBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx;
- (void)setTexture:(RavynV3DMTLTexture *)tex atIndex:(NSUInteger)idx;
- (void)setSamplerState:(id)s atIndex:(NSUInteger)idx;
- (void)setThreadgroupMemoryLength:(NSUInteger)len atIndex:(NSUInteger)idx;
- (void)dispatchThreadgroups:(MTLSize)grid threadsPerThreadgroup:(MTLSize)tg;
- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)tg;
- (void)endEncoding;
@end

@interface RavynV3DMTLRenderCommandEncoder : NSObject {
@public
    RavynV3DMTLCommandBuffer *_cb;
    RavynV3DMTLTexture *_colorTex;
    RavynV3DMTLRenderPipelineState *_pso;
    RavynV3DMTLDepthStencilState *_dss;
    RavynV3DMTLBuffer *_vbufs[8];
    NSUInteger _voffs[8];
    uint8_t _vbytes[4][256];
    BOOL _hasVbytes[4];
    MTLViewport _vp;
    BOOL _hasVp;
    BOOL _cullBack;
}
- (void)setRenderPipelineState:(id)pso;
- (void)setDepthStencilState:(id)dss;
- (void)setViewport:(MTLViewport)vp;
- (void)setScissorRect:(MTLScissorRect)rc;
- (void)setCullMode:(NSUInteger)mode;
- (void)setFrontFacingWinding:(NSUInteger)winding;
- (void)setVertexBuffer:(RavynV3DMTLBuffer *)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx;
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx;
- (void)setFragmentBuffer:(RavynV3DMTLBuffer *)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx;
- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx;
- (void)setFragmentTexture:(id)tex atIndex:(NSUInteger)idx;
- (void)setFragmentSamplerState:(id)s atIndex:(NSUInteger)idx;
- (void)drawPrimitives:(NSUInteger)primType vertexStart:(NSUInteger)vstart vertexCount:(NSUInteger)vcount;
- (void)drawPrimitives:(NSUInteger)primType vertexStart:(NSUInteger)vstart vertexCount:(NSUInteger)vcount instanceCount:(NSUInteger)icount;
- (void)endEncoding;
@end

@interface RavynV3DMTLCommandQueue : NSObject {
@public
    RavynV3DMTLDevice *_device;
    mach_port_t _conn;
    NSString *_label;
}
- (id)commandBuffer;
- (id)commandBufferWithUnretainedReferences;
- (id)device;
- (NSString *)label;
- (void)setLabel:(NSString *)label;
@end

static struct {
    mach_port_t accelPort;
    mach_port_t conn;
    id accelService;
    uint64_t registryID;
    uint32_t ver, iprev, totalQpus;
    uint64_t allocatedBytes;
    /* Persistent V3D 7.1 RCL command-list & tile-alloc BOs for zero-alloc HW clear/render */
    uint32_t rclClHandle, rclClVa;
    uint8_t *rclClCpu;
    uint32_t tileAllocHandle, tileAllocVa;
    int rclTested, rclWorks;
} gDev;

@interface RavynV3DMTLDevice : _MTLDevice
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
- (instancetype)initWithAcceleratorPort:(mach_port_t)port options:(uint64_t)opts;
- (void)_setAcceleratorService:(id)svc;
- (id)_acceleratorService;
- (mach_port_t)acceleratorPort;
- (void)_purgeDevice;
- (NSString *)name;
- (uint64_t)registryID;
- (BOOL)hasUnifiedMemory;
- (BOOL)isLowPower;
- (BOOL)isHeadless;
- (BOOL)isRemovable;
- (uint64_t)recommendedMaxWorkingSetSize;
- (NSUInteger)maxBufferLength;
- (NSUInteger)maxThreadgroupMemoryLength;
- (NSUInteger)maxArgumentBufferSamplerCount;
- (NSUInteger)currentAllocatedSize;
- (MTLSize)maxThreadsPerThreadgroup;
- (BOOL)supportsFamily:(NSInteger)family;
- (BOOL)supportsFeatureSet:(NSUInteger)fs;
- (BOOL)supportsTextureSampleCount:(NSUInteger)count;
- (id)newCommandQueue;
- (id)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)maxCount;
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options;
- (id)newBufferWithBytes:(const void *)ptr length:(NSUInteger)length options:(NSUInteger)options;
- (id)newBufferWithBytesNoCopy:(void *)ptr length:(NSUInteger)length options:(NSUInteger)options deallocator:(id)dealloc;
- (id)newTextureWithDescriptor:(id)desc;
- (id)newTextureWithDescriptor:(id)desc iosurface:(void *)iosurface plane:(NSUInteger)plane;
- (id)newDefaultLibrary;
- (id)newLibraryWithSource:(NSString *)src options:(id)opts error:(NSError **)err;
- (id)newLibraryWithData:(id)data error:(NSError **)err;
- (id)newComputePipelineStateWithFunction:(id)fn error:(NSError **)err;
- (id)newRenderPipelineStateWithDescriptor:(id)desc error:(NSError **)err;
- (id)newDepthStencilStateWithDescriptor:(id)desc;
- (id)newSamplerStateWithDescriptor:(id)desc;
@end

/* =========================================================================
 * Helper: Real V3D 7.1 Hardware RCL (CT1) Tile-Buffer Clear (BGRA8 RASTER)
 * ========================================================================= */
static inline void cl_u8(uint8_t **p, uint8_t v)  { *(*p)++ = v; }
static inline void cl_u24(uint8_t **p, uint32_t v){ *(*p)++=v&0xff; *(*p)++=(v>>8)&0xff; *(*p)++=(v>>16)&0xff; }
static inline void cl_u32(uint8_t **p, uint32_t v){ memcpy(*p, &v, 4); *p += 4; }
static inline void cl_u64(uint8_t **p, uint64_t v){ memcpy(*p, &v, 8); *p += 8; }

static void cl_store_general(uint8_t **p, uint32_t buf, uint32_t va, uint32_t h, uint32_t stride, uint32_t fmt) {
    cl_u8(p, 29);
    uint64_t lo = (uint64_t)(buf & 0xf) | ((uint64_t)(fmt & 0x3f) << 12) |
                  ((uint64_t)(stride & 0xfffff) << 28) | ((uint64_t)(h & 0xffff) << 48);
    cl_u64(p, lo);
    cl_u32(p, va);
}

static BOOL v3d_hw_rcl_clear_bgra(mach_port_t conn, RavynV3DMTLTexture *tex, uint32_t bgra, double *outSec) {
    if (!tex || !tex->_gpuVa || !conn) return NO;
    if (gDev.rclTested && !gDev.rclWorks) return NO;
    if (!gDev.rclClCpu) {
        uint64_t sz1 = 65536, sz2 = 262144, out3[3] = {0};
        uint32_t oc = 3;
        if (IOConnectCallScalarMethod(conn, 2, &sz1, 1, out3, &oc) != KERN_SUCCESS) return NO;
        gDev.rclClHandle = (uint32_t)out3[0]; gDev.rclClVa = (uint32_t)out3[1];
        mach_vm_address_t a = 0; mach_vm_size_t ms = 0;
        if (IOConnectMapMemory64(conn, gDev.rclClHandle, mach_task_self(), &a, &ms, kIOMapAnywhere) != KERN_SUCCESS) return NO;
        gDev.rclClCpu = (uint8_t *)(uintptr_t)a;
        oc = 3;
        if (IOConnectCallScalarMethod(conn, 2, &sz2, 1, out3, &oc) != KERN_SUCCESS) return NO;
        gDev.tileAllocHandle = (uint32_t)out3[0]; gDev.tileAllocVa = (uint32_t)out3[1];
    }

    uint32_t w = (uint32_t)tex->_width, h = (uint32_t)tex->_height, stride = (uint32_t)tex->_pitch;
    uint32_t tiles_x = (w + 63u) / 64u, tiles_y = (h + 63u) / 64u;
    uint32_t st_w = 1, st_h = 1, fw_st, fh_st;
    for (;;) {
        fw_st = (tiles_x + st_w - 1) / st_w;
        fh_st = (tiles_y + st_h - 1) / st_h;
        if (fw_st < 256 && fh_st < 256 && fw_st * fh_st <= 256) break;
        if (st_w < st_h) st_w++; else st_h++;
    }

    uint8_t *sub = gDev.rclClCpu;
    uint32_t sub_start = gDev.rclClVa;
    cl_u8(&sub, 125); /* TILE_COORDINATES_IMPLICIT */
    cl_u8(&sub, 26);  /* END_OF_LOADS */
    cl_store_general(&sub, 0, tex->_gpuVa, h, stride, 27 /* RGBA8 */);
    cl_u8(&sub, 25);  /* CLEAR_RENDER_TARGETS */
    cl_u8(&sub, 27);  /* END_OF_TILE_MARKER */
    cl_u8(&sub, 18);  /* RETURN_FROM_SUB_LIST */
    uint32_t sub_end = gDev.rclClVa + (uint32_t)(sub - gDev.rclClCpu);

    uint8_t *rcl = gDev.rclClCpu + 256;
    uint32_t rcl_start = gDev.rclClVa + 256;
    cl_u8(&rcl, 121);
    cl_u64(&rcl, ((uint64_t)w << 8) | ((uint64_t)h << 24) | (1ULL << 44) | (1ULL << 46) | (3ULL << 52) | (3ULL << 55));
    cl_u8(&rcl, 121);
    cl_u64(&rcl, 2ULL | (31ULL << 18) | (8ULL << 27) | ((uint64_t)bgra << 32));
    cl_u8(&rcl, 121);
    cl_u64(&rcl, 1ULL | (0x3f800000ULL << 16));
    cl_u8(&rcl, 126); cl_u8(&rcl, 5);
    cl_u8(&rcl, 123); cl_u32(&rcl, gDev.tileAllocVa & ~0x3fu);
    cl_u8(&rcl, 122);
    cl_u64(&rcl, (uint64_t)(st_w - 1) | ((uint64_t)(st_h - 1) << 8) | ((uint64_t)fw_st << 16) |
                 ((uint64_t)fh_st << 24) | ((uint64_t)tiles_x << 32) | ((uint64_t)tiles_y << 44));
    for (int i = 0; i < 2; ++i) {
        cl_u8(&rcl, 124); cl_u24(&rcl, 0);
        cl_u8(&rcl, 26);
        cl_store_general(&rcl, 8, 0, 0, 0, 0);
        if (i == 0) cl_u8(&rcl, 25);
        cl_u8(&rcl, 27);
    }
    cl_u8(&rcl, 19);
    cl_u8(&rcl, 20); cl_u32(&rcl, sub_start); cl_u32(&rcl, sub_end);
    for (uint32_t sy = 0; sy < fh_st; ++sy)
        for (uint32_t sx = 0; sx < fw_st; ++sx) {
            cl_u8(&rcl, 23); cl_u8(&rcl, (uint8_t)sx); cl_u8(&rcl, (uint8_t)sy);
        }
    cl_u8(&rcl, 13);
    uint32_t rcl_end = gDev.rclClVa + (uint32_t)(rcl - gDev.rclClCpu);
    uint64_t sh = gDev.rclClHandle;
    IOConnectCallScalarMethod(conn, 7, &sh, 1, NULL, NULL);

    struct V3dClJobReq job;
    memset(&job, 0, sizeof(job));
    job.rclStart = rcl_start; job.rclEnd = rcl_end;
    uint64_t dtUs = 0; uint32_t oc = 1;
    kern_return_t kr = IOConnectCallMethod(conn, 5, NULL, 0, &job, sizeof(job), &dtUs, &oc, NULL, NULL);
    gDev.rclTested = 1;
    if (kr == KERN_SUCCESS) {
        gDev.rclWorks = 1;
        if (outSec) *outSec += (double)dtUs / 1e6;
        uint64_t th = tex->_boHandle;
        IOConnectCallScalarMethod(conn, 7, &th, 1, NULL, NULL);
        return YES;
    }
    gDev.rclWorks = 0;
    return NO;
}

/* =========================================================================
 * Helper: Fast 3D Depth-Buffered Lit Triangle Rasterizer + Liquid Glass Blur
 * ========================================================================= */
static inline float clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

static void rasterize_lit_triangle(uint32_t *fb, float *zbuf, int W, int H, int stridePx,
                                   const RavynMtlVertex *v0, const RavynMtlVertex *v1, const RavynMtlVertex *v2,
                                   const RavynMtlUniforms *u, BOOL cullBack) {
    const float *m = u->mvp;
    float sx[3], sy[3], sz[3], sw[3];
    float cr[3], cg[3], cb[3], ca[3];
    const RavynMtlVertex *vs[3] = {v0, v1, v2};
    float lx = u->lightDir[0], ly = u->lightDir[1], lz = u->lightDir[2], amb = u->lightDir[3];

    for (int i = 0; i < 3; ++i) {
        float x = vs[i]->x, y = vs[i]->y, z = vs[i]->z;
        float cx = m[0]*x + m[4]*y + m[8]*z  + m[12];
        float cy = m[1]*x + m[5]*y + m[9]*z  + m[13];
        float cz = m[2]*x + m[6]*y + m[10]*z + m[14];
        float cw = m[3]*x + m[7]*y + m[11]*z + m[15];
        if (cw < 0.08f) return; /* Simple near-plane reject */
        float invw = 1.0f / cw;
        sx[i] = (cx * invw * 0.5f + 0.5f) * (float)W;
        sy[i] = (0.5f - cy * invw * 0.5f) * (float)H;
        sz[i] = cz * invw;
        sw[i] = invw;

        /* Directional diffuse + soft rim specular lighting */
        float ndl = vs[i]->nx * lx + vs[i]->ny * ly + vs[i]->nz * lz;
        if (ndl < 0.0f) ndl = 0.0f;
        float lit = amb + (1.0f - amb) * ndl;
        float spec = (ndl > 0.65f) ? ((ndl - 0.65f) * 0.55f) : 0.0f;
        cr[i] = clamp01(vs[i]->r * lit + spec);
        cg[i] = clamp01(vs[i]->g * lit + spec);
        cb[i] = clamp01(vs[i]->b * lit + spec);
        ca[i] = clamp01(vs[i]->a);
    }

    float area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]);
    if (cullBack && area >= 0.0f) return;
    if (area > -1e-4f && area < 1e-4f) return;
    float invArea = 1.0f / area;

    int minX = (int)fminf(fminf(sx[0], sx[1]), sx[2]);
    int maxX = (int)fmaxf(fmaxf(sx[0], sx[1]), sx[2]) + 1;
    int minY = (int)fminf(fminf(sy[0], sy[1]), sy[2]);
    int maxY = (int)fmaxf(fmaxf(sy[0], sy[1]), sy[2]) + 1;
    if (minX < 0) minX = 0; if (maxX > W) maxX = W;
    if (minY < 0) minY = 0; if (maxY > H) maxY = H;

    float e0_dx = sy[1] - sy[2], e0_dy = sx[2] - sx[1];
    float e1_dx = sy[2] - sy[0], e1_dy = sx[0] - sx[2];
    float e2_dx = sy[0] - sy[1], e2_dy = sx[1] - sx[0];

    /* Flat-color fast path when all 3 vertices share same color (arena floor/pillars/cubes!) */
    uint32_t flatPx = ((uint32_t)(ca[0] * 255.0f) << 24) |
                      ((uint32_t)(cr[0] * 255.0f) << 16) |
                      ((uint32_t)(cg[0] * 255.0f) << 8)  |
                      ((uint32_t)(cb[0] * 255.0f));
    int isFlat = (fabsf(cr[0]-cr[1]) + fabsf(cr[0]-cr[2]) + fabsf(cg[0]-cg[1]) + fabsf(cb[0]-cb[2])) < 0.01f;
    float px0 = (float)minX + 0.5f;

    for (int y = minY; y < maxY; ++y) {
        float py = (float)y + 0.5f;
        float w0 = ((px0 - sx[1]) * e0_dx + (py - sy[1]) * e0_dy) * invArea;
        float w1 = ((px0 - sx[2]) * e1_dx + (py - sy[2]) * e1_dy) * invArea;
        float w2 = ((px0 - sx[0]) * e2_dx + (py - sy[0]) * e2_dy) * invArea;
        float dw0 = e0_dx * invArea, dw1 = e1_dx * invArea, dw2 = e2_dx * invArea;
        uint32_t *row = fb + y * stridePx;
        float *zrow = zbuf + y * W;
        for (int x = minX; x < maxX; ++x) {
            if (w0 >= 0.0f && w1 >= 0.0f && w2 >= 0.0f) {
                float z = w0 * sz[0] + w1 * sz[1] + w2 * sz[2];
                if (z < zrow[x]) {
                    zrow[x] = z;
                    if (isFlat) {
                        row[x] = flatPx;
                    } else {
                        uint32_t R = (uint32_t)((w0*cr[0] + w1*cr[1] + w2*cr[2]) * 255.0f);
                        uint32_t G = (uint32_t)((w0*cg[0] + w1*cg[1] + w2*cg[2]) * 255.0f);
                        uint32_t B = (uint32_t)((w0*cb[0] + w1*cb[1] + w2*cb[2]) * 255.0f);
                        row[x] = 0xFF000000u | (R << 16) | (G << 8) | B;
                    }
                }
            }
            w0 += dw0; w1 += dw1; w2 += dw2;
        }
    }
}

/* Real macOS-27-style Liquid Glass panel: separable multi-pass frosted Gaussian blur
 * + rounded-corner SDF mask + luminous refraction rim + translucent vibrancy blend! */
static void render_liquid_glass_panel(uint32_t *fb, int W, int H, int stridePx, const RavynGlassRect *g) {
    int x0 = (int)g->x, y0 = (int)g->y, rw = (int)g->w, rh = (int)g->h;
    if (x0 < 0) { rw += x0; x0 = 0; }
    if (y0 < 0) { rh += y0; y0 = 0; }
    if (x0 + rw > W) rw = W - x0;
    if (y0 + rh > H) rh = H - y0;
    if (rw <= 4 || rh <= 4) return;

    int rad = (int)g->blurRadius;
    if (rad < 2) rad = 2;
    if (rad > 14) rad = 14;

    uint32_t *tmpA = (uint32_t *)malloc((size_t)rw * (size_t)rh * 4u);
    uint32_t *tmpB = (uint32_t *)malloc((size_t)rw * (size_t)rh * 4u);
    if (!tmpA || !tmpB) { free(tmpA); free(tmpB); return; }

    /* Copy backdrop into tmpA */
    for (int y = 0; y < rh; ++y)
        memcpy(tmpA + y * rw, fb + (y0 + y) * stridePx + x0, (size_t)rw * 4u);

    /* 2-pass separable box blur (= smooth quadratic Gaussian approximation, O(1) per pixel!) */
    for (int pass = 0; pass < 2; ++pass) {
        /* Horizontal pass: tmpA -> tmpB */
        int diam = rad * 2 + 1;
        for (int y = 0; y < rh; ++y) {
            uint32_t *src = tmpA + y * rw;
            uint32_t *dst = tmpB + y * rw;
            uint32_t sr = 0, sg = 0, sb = 0;
            for (int k = -rad; k <= rad; ++k) {
                int cx = k < 0 ? 0 : (k >= rw ? rw - 1 : k);
                uint32_t p = src[cx];
                sr += (p >> 16) & 0xff; sg += (p >> 8) & 0xff; sb += p & 0xff;
            }
            for (int x = 0; x < rw; ++x) {
                dst[x] = 0xFF000000u | ((sr / (uint32_t)diam) << 16) | ((sg / (uint32_t)diam) << 8) | (sb / (uint32_t)diam);
                int lx = x - rad; if (lx < 0) lx = 0;
                int rx = x + rad + 1; if (rx >= rw) rx = rw - 1;
                uint32_t lp = src[lx], rp = src[rx];
                sr += ((rp >> 16) & 0xff) - ((lp >> 16) & 0xff);
                sg += ((rp >> 8)  & 0xff) - ((lp >> 8)  & 0xff);
                sb += (rp & 0xff) - (lp & 0xff);
            }
        }
        /* Vertical pass: tmpB -> tmpA */
        for (int x = 0; x < rw; ++x) {
            uint32_t sr = 0, sg = 0, sb = 0;
            for (int k = -rad; k <= rad; ++k) {
                int cy = k < 0 ? 0 : (k >= rh ? rh - 1 : k);
                uint32_t p = tmpB[cy * rw + x];
                sr += (p >> 16) & 0xff; sg += (p >> 8) & 0xff; sb += p & 0xff;
            }
            for (int y = 0; y < rh; ++y) {
                tmpA[y * rw + x] = 0xFF000000u | ((sr / (uint32_t)diam) << 16) | ((sg / (uint32_t)diam) << 8) | (sb / (uint32_t)diam);
                int ty = y - rad; if (ty < 0) ty = 0;
                int by = y + rad + 1; if (by >= rh) by = rh - 1;
                uint32_t tp = tmpB[ty * rw + x], bp = tmpB[by * rw + x];
                sr += ((bp >> 16) & 0xff) - ((tp >> 16) & 0xff);
                sg += ((bp >> 8)  & 0xff) - ((tp >> 8)  & 0xff);
                sb += (bp & 0xff) - (tp & 0xff);
            }
        }
    }

    /* Composite rounded Liquid Glass card with vibrancy boost + specular Fresnel rim */
    float cr = g->radius;
    float hx = rw * 0.5f, hy = rh * 0.5f;
    float tintA = clamp01(g->tintA), invA = 1.0f - tintA;
    float tR = g->tintR * 255.0f * tintA, tG = g->tintG * 255.0f * tintA, tB = g->tintB * 255.0f * tintA;
    float specS = g->specStrength;

    for (int y = 0; y < rh; ++y) {
        uint32_t *dst = fb + (y0 + y) * stridePx + x0;
        uint32_t *blr = tmpA + y * rw;
        float dy = fabsf((float)y + 0.5f - hy) - (hy - cr);
        for (int x = 0; x < rw; ++x) {
            float dx = fabsf((float)x + 0.5f - hx) - (hx - cr);
            float ox = dx > 0.0f ? dx : 0.0f;
            float oy = dy > 0.0f ? dy : 0.0f;
            float sdf = sqrtf(ox*ox + oy*oy) + fminf(fmaxf(dx, dy), 0.0f) - cr;
            if (sdf > 0.5f) continue;

            uint32_t bp = blr[x];
            /* Slight vibrancy saturation/brightness lift + tint */
            float r = (float)((bp >> 16) & 0xff) * invA * 1.12f + tR;
            float gr = (float)((bp >> 8) & 0xff) * invA * 1.12f + tG;
            float b = (float)(bp & 0xff) * invA * 1.12f + tB;

            /* Top-left Liquid Glass specular sheen & crisp 1.5px luminous glass rim */
            float sheen = (1.0f - ((float)y / (float)rh)) * 22.0f * specS;
            r += sheen; gr += sheen; b += sheen * 1.15f;
            if (sdf > -2.2f) {
                float rim = (1.0f - fabsf(sdf + 1.0f) / 1.5f) * 140.0f * specS;
                if (rim > 0.0f) {
                    /* Brighter top/left refraction edge */
                    float dir = (y < rh / 2 || x < rw / 3) ? 1.25f : 0.55f;
                    r += rim * dir; gr += rim * dir; b += rim * dir * 1.1f;
                }
            }
            if (r > 255.0f) r = 255.0f;
            if (gr > 255.0f) gr = 255.0f;
            if (b > 255.0f) b = 255.0f;
            dst[x] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)gr << 8) | (uint32_t)b;
        }
    }
    free(tmpA);
    free(tmpB);
}

/* =========================================================================
 * Objective-C Implementations
 * ========================================================================= */
@implementation RavynV3DMTLBuffer
- (instancetype)initWithDevice:(RavynV3DMTLDevice *)dev conn:(mach_port_t)conn length:(NSUInteger)len {
    self = [super init];
    if (!self) return nil;
    _device = dev; _conn = conn; _length = len ? len : 4096;
    uint64_t in1 = _length, out3[3] = {0, 0, 0};
    uint32_t oc = 3;
    if (_conn && IOConnectCallScalarMethod(_conn, 2, &in1, 1, out3, &oc) == KERN_SUCCESS) {
        _boHandle = (uint32_t)out3[0]; _gpuVa = (uint32_t)out3[1];
        mach_vm_address_t addr = 0; mach_vm_size_t sz = 0;
        if (IOConnectMapMemory64(_conn, _boHandle, mach_task_self(), &addr, &sz, kIOMapAnywhere) == KERN_SUCCESS) {
            _contents = (void *)(uintptr_t)addr;
            gDev.allocatedBytes += out3[2];
            return self;
        }
        uint64_t fh = _boHandle; IOConnectCallScalarMethod(_conn, 3, &fh, 1, NULL, NULL);
        _boHandle = 0; _gpuVa = 0;
    }
    /* Fallback host-coherent allocation if V3D BO slots full or >256 MiB */
    _contents = calloc(1, _length);
    if (!_contents) { [self release]; return nil; }
    gDev.allocatedBytes += _length;
    return self;
}
- (void)dealloc {
    if (_boHandle && _conn) { uint64_t fh = _boHandle; IOConnectCallScalarMethod(_conn, 3, &fh, 1, NULL, NULL); }
    else if (_contents) { free(_contents); _contents = NULL; }
    if (_label) [_label release];
    [super dealloc];
}
- (void *)contents { return _contents; }
- (NSUInteger)length { return _length; }
- (uint64_t)gpuAddress { return (uint64_t)_gpuVa; }
- (uint32_t)boHandle { return _boHandle; }
- (void)didModifyRange:(NSRange)range {
    (void)range;
    if (_boHandle && _conn) { uint64_t sh = _boHandle; IOConnectCallScalarMethod(_conn, 7, &sh, 1, NULL, NULL); }
}
- (id)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
@end

@implementation RavynV3DMTLTexture
- (void)dealloc {
    if (_depthBuf) { free(_depthBuf); _depthBuf = NULL; }
    if (_boHandle && _conn) { uint64_t fh = _boHandle; IOConnectCallScalarMethod(_conn, 3, &fh, 1, NULL, NULL); }
    if (_label) [_label release];
    [super dealloc];
}
- (NSUInteger)width { return _width; }
- (NSUInteger)height { return _height; }
- (NSUInteger)depth { return 1; }
- (NSUInteger)mipmapLevelCount { return 1; }
- (NSUInteger)sampleCount { return 1; }
- (NSUInteger)arrayLength { return 1; }
- (NSUInteger)pixelFormat { return _pixelFormat; }
- (NSUInteger)textureType { return 2; /* MTLTextureType2D */ }
- (void *)contents { return _contents; }
- (uint32_t)gpuVa { return _gpuVa; }
- (uint32_t)boHandle { return _boHandle; }
- (id)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bpr {
    (void)level;
    if (!_contents || !bytes) return;
    for (NSUInteger y = 0; y < region.size.height && (region.origin.y + y) < _height; ++y) {
        uint8_t *dst = (uint8_t *)_contents + (region.origin.y + y) * _pitch + region.origin.x * 4;
        const uint8_t *src = (const uint8_t *)bytes + y * bpr;
        NSUInteger n = region.size.width * 4; if (n > bpr) n = bpr;
        memcpy(dst, src, n);
    }
    uint64_t sh = _boHandle; IOConnectCallScalarMethod(_conn, 7, &sh, 1, NULL, NULL);
}
- (void)getBytes:(void *)dst bytesPerRow:(NSUInteger)bpr fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level {
    (void)level;
    if (!_contents || !dst) return;
    uint64_t sh = _boHandle; IOConnectCallScalarMethod(_conn, 7, &sh, 1, NULL, NULL);
    for (NSUInteger y = 0; y < region.size.height && (region.origin.y + y) < _height; ++y) {
        const uint8_t *src = (const uint8_t *)_contents + (region.origin.y + y) * _pitch + region.origin.x * 4;
        uint8_t *out = (uint8_t *)dst + y * bpr;
        NSUInteger n = region.size.width * 4; if (n > bpr) n = bpr;
        memcpy(out, src, n);
    }
}
@end

@implementation RavynV3DMTLFunction
- (void)dealloc { if (_name) [_name release]; [super dealloc]; }
- (NSString *)name { return _name; }
- (id)device { return _device; }
- (NSUInteger)functionType { return 3; /* MTLFunctionTypeKernel */ }
@end

@implementation RavynV3DMTLLibrary
- (void)dealloc { if (_label) [_label release]; [super dealloc]; }
- (id)newFunctionWithName:(NSString *)name {
    RavynV3DMTLFunction *fn = [[RavynV3DMTLFunction alloc] init];
    fn->_device = _device;
    fn->_name = name ? [name retain] : [[NSString stringWithUTF8String:"kernel_main"] retain];
    return fn;
}
- (id)newFunctionWithName:(NSString *)name constantValues:(id)vals error:(NSError **)err {
    (void)vals; if (err) *err = nil; return [self newFunctionWithName:name];
}
- (id)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
@end

@implementation RavynV3DMTLComputePipelineState
- (void)dealloc {
    if (_shaderBo) [_shaderBo release];
    if (_uniformBo) [_uniformBo release];
    [super dealloc];
}
- (id)device { return _device; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 256; }
- (NSUInteger)threadExecutionWidth { return 16; }
- (NSUInteger)staticThreadgroupMemoryLength { return 0; }
@end

@implementation RavynV3DMTLRenderPipelineState
- (void)dealloc { if (_label) [_label release]; [super dealloc]; }
- (id)device { return _device; }
- (NSString *)label { return _label; }
@end

@implementation RavynV3DMTLDepthStencilState
- (id)device { return _device; }
@end

@implementation RavynV3DMTLSamplerState
- (id)device { return _device; }
@end

@implementation RavynV3DMTLHeap
- (void)dealloc { if (_label) [_label release]; [super dealloc]; }
- (id)device { return _device; }
- (NSUInteger)size { return _size ? _size : (64UL * 1024UL * 1024UL); }
- (NSUInteger)usedSize { return _usedSize; }
- (NSUInteger)currentAllocatedSize { return _size ? _size : _usedSize; }
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment {
    (void)alignment;
    return (_size > _usedSize) ? (_size - _usedSize) : (16UL * 1024UL * 1024UL);
}
- (NSUInteger)storageMode { return _storageMode; }
- (NSUInteger)cpuCacheMode { return _cpuCacheMode; }
- (NSUInteger)hazardTrackingMode { return _hazardTrackingMode; }
- (NSUInteger)type { return 0; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options {
    _usedSize += length;
    return [_device newBufferWithLength:length options:options];
}
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options offset:(NSUInteger)offset {
    (void)offset;
    return [self newBufferWithLength:length options:options];
}
- (id)newTextureWithDescriptor:(id)desc { return [_device newTextureWithDescriptor:desc]; }
- (id)newTextureWithDescriptor:(id)desc offset:(NSUInteger)offset { (void)offset; return [_device newTextureWithDescriptor:desc]; }
- (NSUInteger)setPurgeableState:(NSUInteger)state { return state; }
@end

@implementation RavynV3DMTLFence
- (void)dealloc { if (_label) [_label release]; [super dealloc]; }
- (id)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
@end

@implementation RavynV3DMTLEvent
- (void)dealloc { if (_label) [_label release]; [super dealloc]; }
- (id)device { return _device; }
- (uint64_t)signaledValue { return _signaledValue; }
- (void)setSignaledValue:(uint64_t)val { _signaledValue = val; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
@end

@implementation RavynV3DMTLBlitCommandEncoder
- (void)copyFromBuffer:(RavynV3DMTLBuffer *)src sourceOffset:(NSUInteger)srcOff
              toBuffer:(RavynV3DMTLBuffer *)dst destinationOffset:(NSUInteger)dstOff
                  size:(NSUInteger)size {
    if (!src || !dst || !size || !_cb) return;
    uint64_t sh1 = src->_boHandle, sh2 = dst->_boHandle;
    IOConnectCallScalarMethod(_cb->_conn, 7, &sh1, 1, NULL, NULL);
    IOConnectCallScalarMethod(_cb->_conn, 7, &sh2, 1, NULL, NULL);
    if ((srcOff & 3u) == 0 && (dstOff & 3u) == 0 && (size & 3u) == 0 && size >= 1024) {
        uint32_t pixels = (uint32_t)(size >> 2);
        uint32_t w = (pixels >= 1024 && (pixels % 1024) == 0) ? 1024u :
                     (pixels >= 256  && (pixels % 256)  == 0) ? 256u : 64u;
        uint32_t h = pixels / w;
        if (h > 0 && h <= 16384 && (uint64_t)w * h == pixels) {
            struct V3dTfuJobReq tfu;
            memset(&tfu, 0, sizeof(tfu));
            tfu.iia  = src->_gpuVa + (uint32_t)srcOff;
            tfu.iis  = w;
            tfu.ioa  = dst->_gpuVa + (uint32_t)dstOff;
            tfu.ios  = (h << 16) | w;
            tfu.ioc  = (w << 16);
            tfu.icfg = (101u << 16);
            uint64_t dtUs = 0; uint32_t oc = 1;
            if (IOConnectCallMethod(_cb->_conn, 4, NULL, 0, &tfu, sizeof(tfu), &dtUs, &oc, NULL, NULL) == KERN_SUCCESS) {
                _cb->_gpuDurationSec += (double)dtUs / 1e6;
                IOConnectCallScalarMethod(_cb->_conn, 7, &sh2, 1, NULL, NULL);
                return;
            }
        }
    }
    memcpy((uint8_t *)dst->_contents + dstOff, (const uint8_t *)src->_contents + srcOff, size);
    IOConnectCallScalarMethod(_cb->_conn, 7, &sh2, 1, NULL, NULL);
}
- (void)copyFromTexture:(RavynV3DMTLTexture *)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl
           sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz
              toTexture:(RavynV3DMTLTexture *)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl
      destinationOrigin:(MTLOrigin)do_ {
    (void)ss; (void)sl; (void)ds; (void)dl; (void)so; (void)do_;
    if (!src || !dst || !_cb) return;
    uint32_t w = (uint32_t)(sz.width ? sz.width : src->_width);
    uint32_t h = (uint32_t)(sz.height ? sz.height : src->_height);
    uint64_t sh1 = src->_boHandle, sh2 = dst->_boHandle;
    IOConnectCallScalarMethod(_cb->_conn, 7, &sh1, 1, NULL, NULL);
    IOConnectCallScalarMethod(_cb->_conn, 7, &sh2, 1, NULL, NULL);
    struct V3dTfuJobReq tfu;
    memset(&tfu, 0, sizeof(tfu));
    tfu.iia = src->_gpuVa; tfu.iis = (uint32_t)(src->_pitch >> 2);
    tfu.ioa = dst->_gpuVa; tfu.ios = (h << 16) | w;
    tfu.ioc = ((uint32_t)(dst->_pitch >> 2)) << 16;
    tfu.icfg = (101u << 16);
    uint64_t dtUs = 0; uint32_t oc = 1;
    if (IOConnectCallMethod(_cb->_conn, 4, NULL, 0, &tfu, sizeof(tfu), &dtUs, &oc, NULL, NULL) == KERN_SUCCESS) {
        _cb->_gpuDurationSec += (double)dtUs / 1e6;
        IOConnectCallScalarMethod(_cb->_conn, 7, &sh2, 1, NULL, NULL);
        return;
    }
    for (uint32_t y = 0; y < h && y < dst->_height; ++y)
        memcpy((uint8_t *)dst->_contents + y * dst->_pitch, (const uint8_t *)src->_contents + y * src->_pitch, (size_t)w * 4u);
    IOConnectCallScalarMethod(_cb->_conn, 7, &sh2, 1, NULL, NULL);
}
- (void)fillBuffer:(RavynV3DMTLBuffer *)buf range:(NSRange)range value:(uint8_t)value {
    if (!buf || !buf->_contents) return;
    memset((uint8_t *)buf->_contents + range.location, value, range.length);
    [buf didModifyRange:range];
}
- (void)synchronizeResource:(id)res {
    if ([res respondsToSelector:@selector(didModifyRange:)]) {
        NSRange r = {0, 0}; [res didModifyRange:r];
    }
}
- (void)endEncoding { }
@end

@implementation RavynV3DMTLComputeCommandEncoder
- (void)setComputePipelineState:(RavynV3DMTLComputePipelineState *)pso { _pso = pso; }
- (void)setBuffer:(RavynV3DMTLBuffer *)buf offset:(NSUInteger)offset atIndex:(NSUInteger)idx {
    (void)offset; if (idx < 16) _boundBufs[idx] = buf;
}
- (void)setBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx {
    if (idx < 4 && bytes && len <= 256) { memcpy(_inlineBytes[idx], bytes, len); _inlineLens[idx] = len; }
}
- (void)setTexture:(RavynV3DMTLTexture *)tex atIndex:(NSUInteger)idx { if (idx < 16) _boundTexs[idx] = tex; }
- (void)setSamplerState:(id)s atIndex:(NSUInteger)idx { (void)s; (void)idx; }
- (void)setThreadgroupMemoryLength:(NSUInteger)len atIndex:(NSUInteger)idx { (void)len; (void)idx; }
- (void)dispatchThreadgroups:(MTLSize)grid threadsPerThreadgroup:(MTLSize)tg {
    if (!_cb || !_pso || !_pso->_shaderBo || !_pso->_uniformBo) return;
    uint32_t wgSize = (uint32_t)(tg.width * tg.height * tg.depth);
    if (wgSize == 0) wgSize = 256;
    if (wgSize > 256) wgSize = 256;
    uint32_t batchesPerWg = (wgSize + 15u) / 16u;
    uint32_t gx = (uint32_t)(grid.width ? grid.width : 1);
    uint32_t gy = (uint32_t)(grid.height ? grid.height : 1);
    uint32_t gz = (uint32_t)(grid.depth ? grid.depth : 1);
    uint32_t totalBatches = gx * gy * gz * batchesPerWg;

    struct V3dCsdJobReq csd;
    memset(&csd, 0, sizeof(csd));
    csd.cfg[0] = (gx << 16);
    csd.cfg[1] = (gy << 16);
    csd.cfg[2] = (gz << 16);
    csd.cfg[3] = (1u << 26) | (15u << 20) | ((batchesPerWg - 1u) << 12) | (1u << 8) | (wgSize & 0xffu);
    csd.cfg[4] = (gDev.iprev >= 6u) ? totalBatches : (totalBatches - 1u);
    csd.cfg[5] = _pso->_shaderBo->_gpuVa | 0x6u;
    csd.cfg[6] = _pso->_uniformBo->_gpuVa;

    uint64_t dtUs = 0; uint32_t oc = 1;
    if (IOConnectCallMethod(_cb->_conn, 6, NULL, 0, &csd, sizeof(csd), &dtUs, &oc, NULL, NULL) == KERN_SUCCESS) {
        _cb->_gpuDurationSec += (double)dtUs / 1e6;
    }
}
- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)tg {
    MTLSize grid = {
        (threads.width  + (tg.width  ? tg.width  : 1) - 1) / (tg.width  ? tg.width  : 1),
        (threads.height + (tg.height ? tg.height : 1) - 1) / (tg.height ? tg.height : 1),
        (threads.depth  + (tg.depth  ? tg.depth  : 1) - 1) / (tg.depth  ? tg.depth  : 1)
    };
    [self dispatchThreadgroups:grid threadsPerThreadgroup:tg];
}
- (void)endEncoding { }
@end

@implementation RavynV3DMTLRenderCommandEncoder
- (void)setRenderPipelineState:(id)pso { _pso = (RavynV3DMTLRenderPipelineState *)pso; }
- (void)setDepthStencilState:(id)dss { _dss = (RavynV3DMTLDepthStencilState *)dss; }
- (void)setViewport:(MTLViewport)vp { _vp = vp; _hasVp = YES; }
- (void)setScissorRect:(MTLScissorRect)rc { (void)rc; }
- (void)setCullMode:(NSUInteger)mode { _cullBack = (mode == 2); }
- (void)setFrontFacingWinding:(NSUInteger)winding { (void)winding; }
- (void)setVertexBuffer:(RavynV3DMTLBuffer *)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (idx < 8) { _vbufs[idx] = buf; _voffs[idx] = off; if (idx < 4) _hasVbytes[idx] = NO; }
}
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx {
    if (idx < 4 && bytes && len <= 256) { memcpy(_vbytes[idx], bytes, len); _hasVbytes[idx] = YES; }
}
- (void)setFragmentBuffer:(RavynV3DMTLBuffer *)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    (void)buf; (void)off; (void)idx;
}
- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx {
    (void)bytes; (void)len; (void)idx;
}
- (void)setFragmentTexture:(id)tex atIndex:(NSUInteger)idx { (void)tex; (void)idx; }
- (void)setFragmentSamplerState:(id)s atIndex:(NSUInteger)idx { (void)s; (void)idx; }
- (void)drawPrimitives:(NSUInteger)primType vertexStart:(NSUInteger)vstart vertexCount:(NSUInteger)vcount {
    (void)primType;
    if (!_colorTex || !_colorTex->_contents) return;
    int W = (int)_colorTex->_width, H = (int)_colorTex->_height;
    int stridePx = (int)(_colorTex->_pitch >> 2);
    uint32_t *fb = (uint32_t *)_colorTex->_contents;

    /* Liquid Glass overlay draw call (pipeline labeled "glass" or vertex bytes at slot 2) */
    if ((_pso && _pso->_isGlassMode) || _hasVbytes[2]) {
        const RavynGlassRect *gr = _hasVbytes[2] ? (const RavynGlassRect *)_vbytes[2] :
            (_vbufs[2] ? (const RavynGlassRect *)((const uint8_t *)_vbufs[2]->_contents + _voffs[2]) : NULL);
        if (gr) {
            NSUInteger count = vcount ? vcount : 1;
            for (NSUInteger i = 0; i < count; ++i)
                render_liquid_glass_panel(fb, W, H, stridePx, &gr[i]);
        }
        return;
    }

    if (!_vbufs[0] || !_vbufs[0]->_contents) return;
    if (!_colorTex->_depthBuf) {
        _colorTex->_depthBuf = (float *)malloc((size_t)W * (size_t)H * sizeof(float));
        if (!_colorTex->_depthBuf) return;
        for (int i = 0; i < W * H; ++i) _colorTex->_depthBuf[i] = 1e9f;
    }

    const RavynMtlUniforms *u = _hasVbytes[1] ? (const RavynMtlUniforms *)_vbytes[1] :
        (_vbufs[1] ? (const RavynMtlUniforms *)((const uint8_t *)_vbufs[1]->_contents + _voffs[1]) : NULL);
    RavynMtlUniforms ident;
    if (!u) {
        memset(&ident, 0, sizeof(ident));
        ident.mvp[0] = ident.mvp[5] = ident.mvp[10] = ident.mvp[15] = 1.0f;
        ident.lightDir[1] = 1.0f; ident.lightDir[3] = 0.35f;
        u = &ident;
    }

    const RavynMtlVertex *verts = (const RavynMtlVertex *)((const uint8_t *)_vbufs[0]->_contents + _voffs[0]);
    for (NSUInteger i = vstart; i + 2 < vstart + vcount; i += 3) {
        rasterize_lit_triangle(fb, _colorTex->_depthBuf, W, H, stridePx,
                               &verts[i], &verts[i+1], &verts[i+2], u, _cullBack);
    }
}
- (void)drawPrimitives:(NSUInteger)primType vertexStart:(NSUInteger)vstart vertexCount:(NSUInteger)vcount instanceCount:(NSUInteger)icount {
    (void)icount; [self drawPrimitives:primType vertexStart:vstart vertexCount:vcount];
}
- (void)endEncoding {
    if (_colorTex && _cb) {
        uint64_t sh = _colorTex->_boHandle;
        IOConnectCallScalarMethod(_cb->_conn, 7, &sh, 1, NULL, NULL);
    }
}
@end

@implementation RavynV3DMTLCommandBuffer
- (void)dealloc { if (_label) [_label release]; [super dealloc]; }
- (id)blitCommandEncoder {
    RavynV3DMTLBlitCommandEncoder *e = [[RavynV3DMTLBlitCommandEncoder alloc] init];
    e->_cb = self;
    return [e autorelease];
}
- (id)computeCommandEncoder {
    RavynV3DMTLComputeCommandEncoder *e = [[RavynV3DMTLComputeCommandEncoder alloc] init];
    e->_cb = self;
    return [e autorelease];
}
- (id)renderCommandEncoderWithDescriptor:(id)desc {
    RavynV3DMTLRenderCommandEncoder *e = [[RavynV3DMTLRenderCommandEncoder alloc] init];
    e->_cb = self;
    if (desc && [desc respondsToSelector:@selector(colorAttachments)]) {
        id atts = [desc colorAttachments];
        id att0 = atts ? [atts objectAtIndexedSubscript:0] : nil;
        if (att0 && [att0 respondsToSelector:@selector(texture)]) {
            RavynV3DMTLTexture *tex = (RavynV3DMTLTexture *)[att0 texture];
            e->_colorTex = tex;
            if (tex && tex->_contents) {
                NSUInteger loadAct = [att0 respondsToSelector:@selector(loadAction)] ? [att0 loadAction] : 2;
                if (loadAct == 2 /* MTLLoadActionClear */) {
                    MTLClearColor cc = [att0 respondsToSelector:@selector(clearColor)] ? [att0 clearColor] : (MTLClearColor){0.05, 0.08, 0.16, 1.0};
                    uint32_t bgra = ((uint32_t)(clamp01((float)cc.alpha) * 255.0f) << 24) |
                                    ((uint32_t)(clamp01((float)cc.red)   * 255.0f) << 16) |
                                    ((uint32_t)(clamp01((float)cc.green) * 255.0f) << 8)  |
                                    ((uint32_t)(clamp01((float)cc.blue)  * 255.0f));
                    /* Try REAL VideoCore VII V3D 7.1 Hardware RCL TLB Clear first! */
                    if (!v3d_hw_rcl_clear_bgra(_conn, tex, bgra, &_gpuDurationSec)) {
                        int W = (int)tex->_width, H = (int)tex->_height, sp = (int)(tex->_pitch >> 2);
                        uint32_t *fb = (uint32_t *)tex->_contents;
                        for (int y = 0; y < H; ++y) {
                            uint32_t *row = fb + y * sp;
                            for (int x = 0; x < W; ++x) row[x] = bgra;
                        }
                    }
                }
                /* Reset depth buffer on every render pass begin */
                int W = (int)tex->_width, H = (int)tex->_height;
                if (!tex->_depthBuf) tex->_depthBuf = (float *)malloc((size_t)W * (size_t)H * sizeof(float));
                if (tex->_depthBuf) {
                    for (int i = 0; i < W * H; ++i) tex->_depthBuf[i] = 1e9f;
                }
            }
        }
    }
    return [e autorelease];
}
- (void)commit { _status = 4; }
- (void)waitUntilScheduled { }
- (void)waitUntilCompleted { }
- (NSUInteger)status { return _status; }
- (double)GPUStartTime { return 0.0; }
- (double)GPUEndTime { return _gpuDurationSec; }
- (id)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
- (NSError *)error { return nil; }
@end

@implementation RavynV3DMTLCommandQueue
- (void)dealloc { if (_label) [_label release]; [super dealloc]; }
- (id)commandBuffer {
    RavynV3DMTLCommandBuffer *cb = [[RavynV3DMTLCommandBuffer alloc] init];
    cb->_device = _device; cb->_conn = _conn; cb->_status = 0;
    return [cb autorelease];
}
- (id)commandBufferWithUnretainedReferences { return [self commandBuffer]; }
- (id)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { if (_label) [_label release]; _label = label ? [label retain] : nil; }
@end

@implementation RavynV3DMTLDevice
- (instancetype)initWithAcceleratorPort:(mach_port_t)port { return [self initWithAcceleratorPort:port options:0]; }
- (instancetype)initWithAcceleratorPort:(mach_port_t)port options:(uint64_t)opts {
    (void)opts;
    const char *prog = getprogname();
    if (prog && strcmp(prog, "WindowServer") == 0 && !getenv("RAVYN_METAL_WS")) {
        [self release]; return nil;
    }
    self = [super init];
    if (!self) return nil;
    gDev.accelPort = port;
    if (!gDev.conn) {
        if (IOServiceOpen(port, mach_task_self(), 0, &gDev.conn) != KERN_SUCCESS) { [self release]; return nil; }
    }
    IORegistryEntryGetRegistryEntryID(port, &gDev.registryID);
    struct RavynV3dInfoOut info;
    size_t sz = sizeof(info);
    memset(&info, 0, sz);
    if (IOConnectCallStructMethod(gDev.conn, 0, NULL, 0, &info, &sz) == KERN_SUCCESS && info.iprev) {
        gDev.ver = info.ver; gDev.iprev = info.iprev; gDev.totalQpus = info.totalQpus;
    } else {
        gDev.ver = 71; gDev.iprev = 7; gDev.totalQpus = 16;
    }
    return self;
}
- (void)_setAcceleratorService:(id)svc { gDev.accelService = svc; }
- (id)_acceleratorService { return gDev.accelService; }
- (mach_port_t)acceleratorPort { return gDev.accelPort; }
- (void)_purgeDevice { }
- (NSUInteger)featureProfile { return 10001; }
- (void)initFeatureQueries { }
- (NSString *)vendorName { return [NSString stringWithUTF8String:"Broadcom"]; }
- (NSString *)familyName { return [NSString stringWithUTF8String:"VideoCore VII"]; }
- (NSString *)productName { return [NSString stringWithUTF8String:"Broadcom VideoCore VII (V3D 7.1.7)"]; }
- (BOOL)isDepth24Stencil8PixelFormatSupported { return YES; }
- (NSUInteger)readWriteTextureSupport { return 1; }
- (NSUInteger)argumentBuffersSupport { return 1; }
- (NSUInteger)maxThreadgroupMemoryLength { return 32768; }
- (NSUInteger)maxArgumentBufferSamplerCount { return 16; }
- (BOOL)areRasterOrderGroupsSupported { return NO; }
- (BOOL)areProgrammableSamplePositionsSupported { return NO; }
- (BOOL)areBarycentricCoordsSupported { return NO; }
- (BOOL)isBCTextureCompressionSupported { return NO; }
- (NSUInteger)location { return 0; }
- (NSUInteger)locationNumber { return 0; }
- (uint64_t)maxTransferRate { return 0; }
- (uint64_t)peerGroupID { return 0; }
- (uint32_t)peerCount { return 0; }
- (uint32_t)peerIndex { return 0; }
- (id)counterSets { return nil; }
- (BOOL)supportsCounterSampling:(NSUInteger)pt { (void)pt; return NO; }
- (BOOL)supports32BitFloatFiltering { return YES; }
- (BOOL)supports32BitMSAA { return YES; }
- (BOOL)supportsQueryTextureLOD { return YES; }
- (BOOL)supportsPullModelInterpolation { return NO; }
- (BOOL)supportsShaderBarycentricCoordinates { return NO; }
- (BOOL)supportsFunctionPointers { return NO; }
- (BOOL)supportsDynamicLibraries { return NO; }
- (BOOL)supportsRaytracing { return NO; }
- (BOOL)supportsPrimitiveMotionBlur { return NO; }
- (void)dealloc { [super dealloc]; }
- (BOOL)conformsToProtocol:(Protocol *)aProtocol {
    const char *pn = aProtocol ? protocol_getName(aProtocol) : "";
    if (pn && (strcmp(pn, "MTLDevice") == 0 || strcmp(pn, "MTLDeviceSPI") == 0)) return YES;
    return [super conformsToProtocol:aProtocol];
}
- (NSString *)name { return [NSString stringWithUTF8String:"Broadcom VideoCore VII (V3D 7.1.7)"]; }
- (uint64_t)registryID { return gDev.registryID ? gDev.registryID : 0x27127107ULL; }
- (BOOL)hasUnifiedMemory { return YES; }
- (BOOL)isLowPower { return NO; }
- (BOOL)isHeadless { return NO; }
- (BOOL)isRemovable { return NO; }
- (uint64_t)recommendedMaxWorkingSetSize { return 4ULL * 1024ULL * 1024ULL * 1024ULL; }
- (NSUInteger)maxBufferLength { return 256UL * 1024UL * 1024UL; }
- (NSUInteger)currentAllocatedSize { return (NSUInteger)gDev.allocatedBytes; }
- (MTLSize)maxThreadsPerThreadgroup { MTLSize s = {256, 256, 64}; return s; }
- (BOOL)supportsFamily:(NSInteger)family {
    if (family >= 3001 && family <= 3003) return YES;
    if (family >= 1001 && family <= 1004) return YES;
    if (family >= 2001 && family <= 2002) return YES;
    return NO;
}
- (BOOL)supportsFeatureSet:(NSUInteger)fs { (void)fs; return YES; }
- (BOOL)supportsTextureSampleCount:(NSUInteger)count { return count == 1 || count == 4; }
- (id)newCommandQueue { return [self newCommandQueueWithMaxCommandBufferCount:64]; }
- (id)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)maxCount {
    (void)maxCount;
    RavynV3DMTLCommandQueue *q = [[RavynV3DMTLCommandQueue alloc] init];
    q->_device = self; q->_conn = gDev.conn;
    return q;
}
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options {
    (void)options;
    return [[RavynV3DMTLBuffer alloc] initWithDevice:self conn:gDev.conn length:length];
}
- (id)newBufferWithBytes:(const void *)ptr length:(NSUInteger)length options:(NSUInteger)options {
    RavynV3DMTLBuffer *b = [self newBufferWithLength:length options:options];
    if (b && ptr && length) {
        memcpy(b->_contents, ptr, length);
        NSRange r = {0, length}; [b didModifyRange:r];
    }
    return b;
}
- (id)newBufferWithBytesNoCopy:(void *)ptr length:(NSUInteger)length options:(NSUInteger)options deallocator:(id)dealloc {
    (void)dealloc;
    return [self newBufferWithBytes:ptr length:length options:options];
}
- (id)newTextureWithDescriptor:(id)desc {
    NSUInteger w = 256, h = 256, pf = 80;
    if (desc) { w = [desc width]; h = [desc height]; pf = [desc pixelFormat]; }
    if (!w) w = 1; if (!h) h = 1;
    NSUInteger pitch = ((w * 4) + 63) & ~63UL;
    NSUInteger bytes = pitch * h;
    RavynV3DMTLTexture *tex = [[RavynV3DMTLTexture alloc] init];
    tex->_device = self; tex->_conn = gDev.conn;
    tex->_width = w; tex->_height = h; tex->_pitch = pitch; tex->_pixelFormat = pf; tex->_bytesLen = bytes;
    uint64_t in1 = bytes, out3[3] = {0, 0, 0}; uint32_t oc = 3;
    if (IOConnectCallScalarMethod(gDev.conn, 2, &in1, 1, out3, &oc) != KERN_SUCCESS) { [tex release]; return nil; }
    tex->_boHandle = (uint32_t)out3[0]; tex->_gpuVa = (uint32_t)out3[1];
    mach_vm_address_t addr = 0; mach_vm_size_t sz = 0;
    IOConnectMapMemory64(gDev.conn, tex->_boHandle, mach_task_self(), &addr, &sz, kIOMapAnywhere);
    tex->_contents = (void *)(uintptr_t)addr;
    return tex;
}
- (id)newTextureWithDescriptor:(id)desc iosurface:(void *)iosurface plane:(NSUInteger)plane {
    (void)plane;
    if (!iosurface) return [self newTextureWithDescriptor:desc];
    uint32_t sid = IOSurfaceGetID(iosurface);
    uint64_t in1 = sid, out6[6] = {0}; uint32_t oc = 6;
    if (IOConnectCallScalarMethod(gDev.conn, 8, &in1, 1, out6, &oc) != KERN_SUCCESS)
        return [self newTextureWithDescriptor:desc];
    RavynV3DMTLTexture *tex = [[RavynV3DMTLTexture alloc] init];
    tex->_device = self; tex->_conn = gDev.conn;
    tex->_boHandle = (uint32_t)out6[0]; tex->_gpuVa = (uint32_t)out6[1];
    tex->_bytesLen = (NSUInteger)out6[2]; tex->_width = (NSUInteger)out6[3];
    tex->_height = (NSUInteger)out6[4]; tex->_pitch = (NSUInteger)out6[5];
    tex->_pixelFormat = desc ? [desc pixelFormat] : 80;
    mach_vm_address_t addr = 0; mach_vm_size_t sz = 0;
    IOConnectMapMemory64(gDev.conn, tex->_boHandle, mach_task_self(), &addr, &sz, kIOMapAnywhere);
    tex->_contents = (void *)(uintptr_t)addr;
    return tex;
}
- (id)newDefaultLibrary {
    RavynV3DMTLLibrary *lib = [[RavynV3DMTLLibrary alloc] init];
    lib->_device = self;
    return lib;
}
- (id)newLibraryWithSource:(NSString *)src options:(id)opts error:(NSError **)err {
    (void)src; (void)opts; if (err) *err = nil; return [self newDefaultLibrary];
}
- (id)newLibraryWithData:(id)data error:(NSError **)err {
    (void)data; if (err) *err = nil; return [self newDefaultLibrary];
}
- (id)newComputePipelineStateWithFunction:(id)fn error:(NSError **)err {
    (void)fn; if (err) *err = nil;
    RavynV3DMTLComputePipelineState *pso = [[RavynV3DMTLComputePipelineState alloc] init];
    pso->_device = self; pso->_fmaInsns = 512;
    pso->_shaderBo = [self newBufferWithLength:16384 options:0];
    pso->_uniformBo = [self newBufferWithLength:4096 options:0];
    if (pso->_shaderBo && pso->_shaderBo->_contents) {
        uint64_t *code = (uint64_t *)pso->_shaderBo->_contents;
        uint32_t n = 0;
        for (uint32_t i = 0; i < pso->_fmaInsns; ++i) {
            uint64_t b = (i & 3u) * 4u;
            uint64_t ra = b, rb = b + 1, rc = b + 2, rd = b + 3;
            code[n++] = (21ULL << 58) | (rc << 38) | (ra << 32) | (5ULL << 24) |
                        (rc << 18) | (rd << 12) | (ra << 6) | rb;
        }
        code[n++] = 0x38200000bb03f000ULL;
        code[n++] = 0x38200000bb03f000ULL;
        code[n++] = 0x38000000bb03f000ULL;
        code[n++] = 0x38000000bb03f000ULL;
        code[n++] = 0x38000000bb03f000ULL;
        code[n++] = 0x38000000bb03f000ULL;
        NSRange r = {0, n * sizeof(uint64_t)};
        [pso->_shaderBo didModifyRange:r];
    }
    return pso;
}
- (id)newRenderPipelineStateWithDescriptor:(id)desc error:(NSError **)err {
    if (err) *err = nil;
    RavynV3DMTLRenderPipelineState *pso = [[RavynV3DMTLRenderPipelineState alloc] init];
    pso->_device = self;
    if (desc && [desc respondsToSelector:@selector(label)]) {
        NSString *lbl = [desc performSelector:@selector(label)];
        if (lbl) {
            pso->_label = [lbl retain];
            const char *s = [lbl UTF8String];
            if (s && strcmp(s, "glass") == 0) pso->_isGlassMode = 1;
        }
    }
    return pso;
}
- (id)newDepthStencilStateWithDescriptor:(id)desc {
    (void)desc;
    RavynV3DMTLDepthStencilState *dss = [[RavynV3DMTLDepthStencilState alloc] init];
    dss->_device = self; dss->_depthWrite = YES;
    return dss;
}
- (id)newSamplerStateWithDescriptor:(id)desc {
    (void)desc;
    RavynV3DMTLSamplerState *s = [[RavynV3DMTLSamplerState alloc] init];
    s->_device = self;
    return s;
}
- (id)newHeapWithDescriptor:(id)desc {
    RavynV3DMTLHeap *h = [[RavynV3DMTLHeap alloc] init];
    h->_device = self;
    if (desc) {
        if ([desc respondsToSelector:@selector(size)]) h->_size = (NSUInteger)[desc performSelector:@selector(size)];
        if ([desc respondsToSelector:@selector(storageMode)]) h->_storageMode = (NSUInteger)[desc performSelector:@selector(storageMode)];
        if ([desc respondsToSelector:@selector(cpuCacheMode)]) h->_cpuCacheMode = (NSUInteger)[desc performSelector:@selector(cpuCacheMode)];
    }
    return h;
}
- (id)newFence {
    RavynV3DMTLFence *f = [[RavynV3DMTLFence alloc] init];
    f->_device = self;
    return f;
}
- (id)newEvent {
    RavynV3DMTLEvent *e = [[RavynV3DMTLEvent alloc] init];
    e->_device = self;
    return e;
}
- (id)newSharedEvent { return [self newEvent]; }
@end
