// WindowServer's recordings in formats that need one render target of two Y'CbCr planes: there must always be a target
// (SkyLight's own assertion ends WindowServer without one), and a pass on it draws, clears and leaves alone what an
// Apple GPU does. Run under the name WindowServer, with the plug-in and mfcs_ycbcr.metal; the jobs run on
// picture_model.h (libwebjobs.dylib), as there is no V3D here, and the plug-in's kernels on this Mac's GPU. The colours
// a kernel makes are compared with an Apple GPU's by tests/graphics/mfcs/ycbcr_check.m.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include "ycbcr_target.h"
#include <dlfcn.h>
#include <mach/mach.h>
#include <unistd.h>
extern mach_port_t gWebGLHostAccelerator;
void web_jobs_totals(uint64_t t[8]);

static int fails;
#define CHECK(c, ...)                                                                                        \
    do {                                                                                                     \
        const int good = !!(c);                                                                              \
        printf(good ? "ok   " : "FAIL ");                                                                    \
        printf(__VA_ARGS__);                                                                                 \
        printf("\n");                                                                                        \
        fails += !good;                                                                                      \
    } while (0)
#define NEED(x)                                                                                              \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            printf("FAIL line %d: %s\n", __LINE__, #x);                                                      \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)

/* --- the plug-in's dispatches, made again on this Mac's GPU */
static id<MTLDevice> apple;
static id<MTLLibrary> kernels;
static __unsafe_unretained id<MTLBuffer> bound[3];
static NSUInteger boundAt[3];
static struct malum_ycbcr_planes planes;
static unsigned stores, loads, unread; /* unread: pixels a load of the whole surface left out */
static bool counted;
static void (*theirSetBuffer)(id, SEL, id, NSUInteger, NSUInteger);
static void (*theirSetBytes)(id, SEL, const void *, NSUInteger, NSUInteger);
static void (*theirDispatch)(id, SEL, MTLSize, MTLSize);
static void set_buffer(id self, SEL s, id b, NSUInteger at, NSUInteger i) {
    if (i < 3) bound[i] = b, boundAt[i] = at;
    theirSetBuffer(self, s, b, at, i);
}
static void set_bytes(id self, SEL s, const void *p, NSUInteger n, NSUInteger i) {
    if (i == 3 && n == sizeof planes) memcpy(&planes, p, n), counted = true;
    theirSetBytes(self, s, p, n, i);
}
static void dispatch(id self, SEL s, MTLSize threads, MTLSize group) {
    theirDispatch(self, s, threads, group);
    if (!counted) return;
    counted = false;
    const bool load = threads.width == planes.size[0];
    load ? loads++ : stores++;
    const size_t lengths[3] = {planes.size[1] * planes.size[2] * 4, planes.size[1] * planes.rows[0] * 4,
                               planes.size[1] / planes.rows[2] * planes.rows[1] * 4};
    id<MTLBuffer> b[3];
    for (int i = 0; i < 3; i++) {
        NEED(bound[i].contents);
        b[i] = [apple newBufferWithBytes:(uint8_t *)bound[i].contents + boundAt[i]
                                  length:lengths[i]
                                 options:MTLResourceStorageModeShared];
    }
    NSError *e = nil;
    NSString *name = load ? @"malum_load_ycbcr" : @"malum_store_ycbcr";
    id<MTLComputePipelineState> k =
        [apple newComputePipelineStateWithFunction:[kernels newFunctionWithName:name] error:&e];
    NEED(k);
    id<MTLCommandBuffer> c = [[apple newCommandQueue] commandBuffer];
    id<MTLComputeCommandEncoder> n = [c computeCommandEncoder];
    [n setComputePipelineState:k];
    for (int i = 0; i < 3; i++)
        [n setBuffer:b[i] offset:0 atIndex:i];
    [n setBytes:&planes length:sizeof planes atIndex:3];
    [n dispatchThreads:threads threadsPerThreadgroup:group];
    [n endEncoding];
    [c commit];
    [c waitUntilCompleted];
    NEED(c.status == MTLCommandBufferStatusCompleted);
    for (int i = load ? 0 : 1; i < (load ? 1 : 3); i++)
        memcpy((uint8_t *)bound[i].contents + boundAt[i], b[i].contents, lengths[i]);
    if (load && (planes.rows[3] & 2))
        for (unsigned y = 0; y < planes.size[1]; y++)
            for (unsigned x = 0; x < planes.size[0]; x++)
                unread += ((const uint32_t *)b[0].contents)[y * planes.size[2] + 2 * x + 1] >> 16 != 0x3c00;
}
static void take(const char *name, IMP ours, void *theirs) {
    Method m =
        class_getInstanceMethod(objc_getClass("MalumV3DComputeCommandEncoder"), sel_registerName(name));
    NEED(m);
    *(IMP *)theirs = method_setImplementation(m, ours);
}

/* --- what SkyLight does */
enum { W = 64, H = 32 };
static id<MTLRenderPipelineState> pipeline(id<MTLDevice> d, NSUInteger format, bool over) {
    id lib = (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass("MalumV3DLibrary"), 0));
    Ivar src = class_getInstanceVariable(object_getClass(lib), "_rvSrc");
    NEED(src);
    *(int *)((uint8_t *)(__bridge void *)lib + ivar_getOffset(src)) = 2; /* SkyLight's */
    MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
    p.vertexFunction = [lib newFunctionWithName:@"SimpleVertex"];
    p.fragmentFunction = [lib newFunctionWithName:@"UberResampleLanczosFragmentBGRA"];
    NSString *dir = @"/System/Library/PrivateFrameworks/SkyLight.framework";
    id<MTLFunction> vertex = nil;
    for (NSString *f in [[NSFileManager defaultManager] enumeratorAtPath:dir])
        if (!vertex && [f hasSuffix:@".metallib"])
            vertex = [[apple newLibraryWithURL:[NSURL fileURLWithPath:[dir stringByAppendingPathComponent:f]]
                                         error:nil] newFunctionWithName:@"SimpleVertex"];
    NEED(vertex);
    MTLVertexDescriptor *v = [MTLVertexDescriptor vertexDescriptor];
    unsigned at = 0;
    for (MTLVertexAttribute *a in vertex.vertexAttributes) {
        v.attributes[a.attributeIndex].format =
            a.attributeType == MTLDataTypeFloat4 ? MTLVertexFormatFloat4 : MTLVertexFormatFloat2;
        v.attributes[a.attributeIndex].offset = at;
        at += 16;
    }
    if (at) v.layouts[0].stride = at, p.vertexDescriptor = v;
    p.colorAttachments[0].pixelFormat = (MTLPixelFormat)format;
    p.colorAttachments[0].blendingEnabled = over;
    p.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    NSError *e = nil;
    id<MTLRenderPipelineState> s = [d newRenderPipelineStateWithDescriptor:p error:&e];
    if (!s) printf("pipeline: %s\n", e.localizedDescription.UTF8String);
    return s;
}
static id<MTLTexture> target(id<MTLDevice> d, IOSurfaceRef io, NSUInteger format, NSUInteger w,
                             NSUInteger h) {
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)format
                                                                                 width:w
                                                                                height:h
                                                                             mipmapped:NO];
    t.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    return [d newTextureWithDescriptor:t iosurface:io plane:0];
}
static IOSurfaceRef surface(const struct malum_ycbcr_format *f, unsigned w, unsigned h) {
    const unsigned b = f->ten ? 2 : 1, row = (w * b + 63) & ~63u;
    return IOSurfaceCreate((__bridge CFDictionaryRef) @{
        (id)kIOSurfaceWidth : @(w),
        (id)kIOSurfaceHeight : @(h),
        (id)kIOSurfacePixelFormat : @(f->surface),
        (id)kIOSurfacePlaneInfo : @[
            @{
                (id)kIOSurfacePlaneWidth : @(w),
                (id)kIOSurfacePlaneHeight : @(h),
                (id)kIOSurfacePlaneBytesPerElement : @(b),
                (id)kIOSurfacePlaneBytesPerRow : @(row)
            },
            @{
                (id)kIOSurfacePlaneWidth : @(w / f->across),
                (id)kIOSurfacePlaneHeight : @(h / f->down),
                (id)kIOSurfacePlaneBytesPerElement : @(2 * b),
                (id)kIOSurfacePlaneBytesPerRow : @(row * 2 / f->across)
            }
        ]
    });
}
static unsigned sample(IOSurfaceRef s, const struct malum_ycbcr_format *f, int p, unsigned x, unsigned y) {
    const uint8_t *b =
        (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(s, p) + y * IOSurfaceGetBytesPerRowOfPlane(s, p);
    return f->ten ? ((const uint16_t *)b)[x] : b[x];
}

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    alarm(120);
    @autoreleasepool {
        NEED(argc == 3 && dlopen(argv[1], RTLD_NOW));
        NSError *err = nil;
        apple = MTLCreateSystemDefaultDevice();
        kernels = [apple newLibraryWithSource:[NSString stringWithContentsOfFile:@(argv[2])
                                                                        encoding:NSUTF8StringEncoding
                                                                           error:&err]
                                      options:nil
                                        error:&err];
        NEED(kernels);
        mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &gWebGLHostAccelerator);
        id<MTLDevice> d = ((id(*)(id, SEL, mach_port_t))objc_msgSend)(
            [objc_getClass(MALUM_DEVICE_CLASS) alloc], sel_registerName("initWithAcceleratorPort:"),
            gWebGLHostAccelerator);
        NEED(d);
        take("setBuffer:offset:atIndex:", (IMP)set_buffer, &theirSetBuffer);
        take("setBytes:length:atIndex:", (IMP)set_bytes, &theirSetBytes);
        take("dispatchThreads:threadsPerThreadgroup:", (IMP)dispatch, &theirDispatch);
        const SEL asks = sel_registerName("supportsYCBCRFormats12");
        CHECK([d respondsToSelector:asks] && ((BOOL(*)(id, SEL))objc_msgSend)(d, asks),
              "the device takes two-plane Y'CbCr targets");
        id<MTLCommandQueue> q = [d newCommandQueue];
        id<MTLBuffer> zero = [d newBufferWithLength:65536 options:MTLResourceStorageModeShared];
        memset(zero.contents, 0, 65536);
        MTLTextureDescriptor *t =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:W
                                                              height:H
                                                           mipmapped:NO];
        t.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> screen = [d newTextureWithDescriptor:t];

        static const char *const what[] = {"drawn whole",    "a part drawn",      "a part drawn on red",
                                           "cleared to red", "a part drawn over", "nothing drawn"};
        for (unsigned i = 0; i < sizeof malum_ycbcr_formats / sizeof *malum_ycbcr_formats; i++)
            for (unsigned k = 0; k < 6; k++)
                @autoreleasepool {
                    const struct malum_ycbcr_format *f = &malum_ycbcr_formats[i];
                    const char name[5] = {(char)(f->surface >> 24), (char)(f->surface >> 16),
                                          (char)(f->surface >> 8), (char)f->surface, 0};
                    const bool clears = k == 2 || k == 3, draws = k != 3 && k != 5;
                    const unsigned pw = !draws ? 0
                                        : k    ? 18
                                               : W,
                                   ph = !draws ? 0
                                        : k    ? 10
                                               : H,
                                   one = f->ten ? 4 : 1;
                    IOSurfaceRef io = surface(f, W, H);
                    NEED(io);
                    /* what RGB can show, so that loading it gives it back */
                    const unsigned old[3] = {(f->ten ? 90 * 4 << 6 : 90), (f->ten ? 120 * 4 << 6 : 120),
                                             (f->ten ? 131 * 4 << 6 : 131)};
                    IOSurfaceLock(io, 0, NULL);
                    for (int p = 0; p < 2; p++) {
                        uint8_t *b = IOSurfaceGetBaseAddressOfPlane(io, p);
                        const size_t n =
                            IOSurfaceGetBytesPerRowOfPlane(io, p) * IOSurfaceGetHeightOfPlane(io, p);
                        for (size_t x = 0; x < n / (f->ten ? 2 : 1); x++)
                            if (f->ten)
                                ((uint16_t *)b)[x] = (uint16_t)old[p ? 1 + x % 2 : 0];
                            else
                                b[x] = (uint8_t)old[p ? 1 + x % 2 : 0];
                    }
                    IOSurfaceUnlock(io, 0, NULL);
                    id<MTLTexture> x = target(d, io, f->metal, W, H);
                    if (!x) {
                        CHECK(false, "%s: a target", name);
                        CFRelease(io);
                        break;
                    }
                    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
                    r.colorAttachments[0].texture = x;
                    r.colorAttachments[0].loadAction = clears ? MTLLoadActionClear : MTLLoadActionLoad;
                    r.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 0, 0);
                    r.colorAttachments[0].storeAction = MTLStoreActionStore;
                    stores = loads = 0;
                    id<MTLCommandBuffer> c = [q commandBuffer];
                    id<MTLRenderCommandEncoder> e = [c renderCommandEncoderWithDescriptor:r];
                    if (draws) {
                        id<MTLRenderPipelineState> s = pipeline(d, f->metal, k == 4);
                        NEED(s);
                        [e setRenderPipelineState:s];
                        for (unsigned n = 0; n < 4; n++) {
                            [e setVertexBuffer:zero offset:0 atIndex:n];
                            [e setFragmentBuffer:zero offset:0 atIndex:n];
                            [e setFragmentTexture:screen atIndex:n];
                        }
                        if (k) [e setScissorRect:(MTLScissorRect){0, 0, pw, ph}];
                        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                    }
                    [e endEncoding];
                    [c commit];
                    [c waitUntilCompleted];
                    uint64_t totals[8];
                    web_jobs_totals(totals);
                    /* red, as the M1 stores it (BT.601, no matrix on the surface) */
                    static const unsigned red[2][2][3] = {{{81, 90, 240}, {76, 85, 255}},
                                                          {{326, 361, 960}, {306, 339, 1023}}};
                    unsigned drawn = 0, inside = 0, wrong = 0;
                    IOSurfaceLock(io, kIOSurfaceLockReadOnly, NULL);
                    for (int p = 0; p < 2; p++)
                        for (unsigned y = 0; y < (p ? H / f->down : H); y++)
                            for (unsigned a = 0; a < (p ? 2 * W / f->across : W); a++) {
                                const unsigned col = p ? a / 2 * f->across : a, row = p ? y * f->down : y;
                                const unsigned v = sample(io, f, p, a, y), c = p ? 1 + a % 2 : 0;
                                const unsigned rest =
                                    clears ? red[f->ten][f->full][c] << (f->ten ? 6 : 0) : old[c];
                                if (col < pw && row < ph) {
                                    inside++, drawn += v != rest;
                                } else if (k ==
                                           4) { /* loaded and stored again: a step at most, as on the M1 */
                                    wrong += abs((int)(v >> (f->ten ? 6 : 0)) -
                                                 (int)(rest >> (f->ten ? 6 : 0))) > 1;
                                } else {
                                    wrong += v != rest;
                                }
                            }
                    IOSurfaceUnlock(io, kIOSurfaceLockReadOnly, NULL);
                    (void)one;
                    CHECK(!wrong && drawn >= inside * 8 / 10 && stores == (k != 5) && loads == (k == 4) &&
                              !totals[5] && c.status == MTLCommandBufferStatusCompleted,
                          "%s %s: %u of %u drawn, %u wrong elsewhere; %u stores, %u loads", name, what[k],
                          drawn, inside, wrong, stores, loads);
                    CFRelease(io);
                }
        /* the smallest and a large recording, and a draw that reads such a surface */
        static const unsigned sizes[][2] = {{2, 2}, {3840, 2160}, {W, H}};
        for (unsigned i = 0; i < 6; i++)
            @autoreleasepool {
                const struct malum_ycbcr_format *f = malum_ycbcr_formats;
                while (f->surface != (i & 1 ? 'x420' : '420v'))
                    f++;
                const unsigned w = sizes[i / 2][0], h = sizes[i / 2][1], c = f->ten ? 326 << 6 : 81;
                const bool reads = i / 2 == 2;
                IOSurfaceRef io = surface(f, w, h), from = surface(f, w, h);
                NEED(io && from);
                id<MTLTexture> x = target(d, io, f->metal, w, h), y = target(d, from, f->metal, w, h);
                NEED(x && y);
                MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
                r.colorAttachments[0].texture = x;
                r.colorAttachments[0].loadAction = MTLLoadActionClear;
                r.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 0, 1);
                r.colorAttachments[0].storeAction = MTLStoreActionStore;
                stores = loads = 0;
                id<MTLCommandBuffer> b = [q commandBuffer];
                id<MTLRenderCommandEncoder> e = [b renderCommandEncoderWithDescriptor:r];
                if (reads) {
                    [e setRenderPipelineState:pipeline(d, f->metal, false)];
                    for (unsigned n = 0; n < 4; n++) {
                        [e setVertexBuffer:zero offset:0 atIndex:n];
                        [e setFragmentBuffer:zero offset:0 atIndex:n];
                        [e setFragmentTexture:y atIndex:n];
                    }
                    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                }
                [e endEncoding];
                [b commit];
                [b waitUntilCompleted];
                unsigned wrong = 0;
                for (unsigned v = 0; v < h; v++)
                    for (unsigned u = 0; u < w; u++)
                        wrong += sample(io, f, 0, u, v) != c;
                CHECK((reads ? wrong > w * h / 2 : !wrong) && stores == 1 && loads == reads && !unread,
                      "%s %u x %u %s: %u other samples; %u stores, %u loads, %u pixels not read",
                      i & 1 ? "x420" : "420v", w, h, reads ? "from such a surface" : "cleared to red", wrong,
                      stores, loads, unread);
                CFRelease(io);
                CFRelease(from);
            }
        /* a recording larger than V3D can draw has a target too, and draws nothing */
        for (unsigned i = 0; i < 2; i++)
            @autoreleasepool {
                const struct malum_ycbcr_format bgra = {'BGRA', 80, 1, 1, false, false},
                                                *f = i ? malum_ycbcr_formats : &bgra;
                IOSurfaceRef io = i ? surface(f, 8192, 64) : IOSurfaceCreate((__bridge CFDictionaryRef) @{
                    (id)kIOSurfaceWidth : @8192,
                    (id)kIOSurfaceHeight : @64,
                    (id)kIOSurfacePixelFormat : @(f->surface),
                    (id)kIOSurfaceBytesPerElement : @4
                });
                NEED(io);
                id<MTLTexture> x = target(d, io, f->metal, 8192, 64);
                bool ran = false;
                if (x) {
                    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
                    r.colorAttachments[0].texture = x;
                    r.colorAttachments[0].loadAction = MTLLoadActionLoad;
                    r.colorAttachments[0].storeAction = MTLStoreActionStore;
                    id<MTLCommandBuffer> c = [q commandBuffer];
                    id<MTLRenderCommandEncoder> e = [c renderCommandEncoderWithDescriptor:r];
                    [e setRenderPipelineState:pipeline(d, f->metal, false)];
                    for (unsigned n = 0; n < 4; n++) {
                        [e setVertexBuffer:zero offset:0 atIndex:n];
                        [e setFragmentBuffer:zero offset:0 atIndex:n];
                        [e setFragmentTexture:screen atIndex:n];
                    }
                    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                    [e endEncoding];
                    [c commit];
                    [c waitUntilCompleted];
                    ran = c.status == MTLCommandBufferStatusCompleted;
                }
                CHECK(x && ran, "8192 x 64 in %s: a target %s, a pass %s", i ? "420v" : "BGRA",
                      x ? "is there" : "is missing", ran ? "ends" : "fails");
                CFRelease(io);
            }
        printf("%s\n", fails ? "FAILED" : "PASSED");
        return fails ? 1 : 0;
    }
}
