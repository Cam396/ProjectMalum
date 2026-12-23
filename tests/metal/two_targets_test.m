// WindowServer draws a 420v recording with one pipeline that fills luma and chroma, the two planes of a surface, as
// two colour attachments. What such a pass draws, clears and leaves alone, against what Apple's M1 does with the same
// attachments. Run under the name WindowServer; the jobs run on picture_model.h (libwebjobs.dylib), as there is no V3D
// here: a draw fills its scissor, with values that stand for what the shader would give.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <stdbool.h>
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

enum { SIZE = 64, BEFORE = 7 };
struct count {
    unsigned drawn, cleared, kept;
};
/* The first 'drawn' x 'drawn' pixels should be the draw's, the rest of 'area' x 'area' cleared, and all others as they
 * were. The model's values are hashes, so in 8 bits one in 256 looks like either: a draw counts as whole when nine of
 * ten pixels are neither. */
static struct count count(const uint8_t *p, size_t row, unsigned size, unsigned bytes, const uint8_t *clear,
                          unsigned drawn, unsigned area, bool clears) {
    static const uint8_t before[4] = {BEFORE, BEFORE, BEFORE, BEFORE};
    struct count c = {0};
    for (unsigned y = 0; y < size; y++)
        for (unsigned x = 0; x < size; x++) {
            const uint8_t *q = p + y * row + x * bytes;
            const bool isBefore = !memcmp(q, before, bytes), isClear = !memcmp(q, clear, bytes);
            if (x < drawn && y < drawn)
                c.drawn += !isBefore && !isClear;
            else if (clears && x < area && y < area)
                c.cleared += isClear;
            else
                c.kept += isBefore;
        }
    if (c.drawn >= drawn * drawn * 9 / 10) c.drawn = drawn * drawn;
    return c;
}
// what SkyLight's functions take, as Apple's compiler tells it on this machine
static id<MTLRenderPipelineState> pipeline(id<MTLDevice> d, NSString *fragment, const MTLPixelFormat *format,
                                           unsigned targets) {
    id lib = (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass("MalumV3DLibrary"), 0));
    Ivar src = class_getInstanceVariable(object_getClass(lib), "_rvSrc");
    NEED(src);
    *(int *)((uint8_t *)(__bridge void *)lib + ivar_getOffset(src)) = 2; /* SkyLight's */
    MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
    p.vertexFunction = [lib newFunctionWithName:@"SimpleVertex"];
    p.fragmentFunction = [lib newFunctionWithName:fragment];
    NSString *dir = @"/System/Library/PrivateFrameworks/SkyLight.framework";
    id<MTLFunction> vertex = nil;
    id<MTLDevice> apple = MTLCreateSystemDefaultDevice();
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
    for (unsigned i = 0; i < targets; i++)
        p.colorAttachments[i].pixelFormat = format[i];
    NSError *e = nil;
    id<MTLRenderPipelineState> s = [d newRenderPipelineStateWithDescriptor:p error:&e];
    if (!s) printf("pipeline: %s\n", e.localizedDescription.UTF8String);
    return s;
}

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    alarm(120);
    @autoreleasepool {
        NEED(argc == 2 && dlopen(argv[1], RTLD_NOW));
        mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &gWebGLHostAccelerator);
        id<MTLDevice> d = ((id(*)(id, SEL, mach_port_t))objc_msgSend)(
            [objc_getClass(MALUM_DEVICE_CLASS) alloc], sel_registerName("initWithAcceleratorPort:"),
            gWebGLHostAccelerator);
        NEED(d);
        id<MTLCommandQueue> q = [d newCommandQueue];
        id<MTLBuffer> zero = [d newBufferWithLength:65536 options:MTLResourceStorageModeShared];
        memset(zero.contents, 0, 65536);
        MTLTextureDescriptor *t =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:SIZE
                                                              height:SIZE
                                                           mipmapped:NO];
        t.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> screen = [d newTextureWithDescriptor:t];

        /* the M1's counts (drawn, cleared, kept) for luma of 64 x 64 */
        static const struct {
            const char *what;
            bool ten, plane, clears,
                draws; /* 10 bits a sample; chroma: the surface's plane or a texture as big as luma */
            struct count luma, chroma;
        } k[] = {
            {"8 bit, both planes", 0, 1, 0, 1, {1024, 0, 3072}, {1024, 0, 0}},
            {"8 bit, both planes, clear", 0, 1, 1, 1, {256, 768, 3072}, {256, 768, 0}},
            {"8 bit, chroma as big as luma", 0, 0, 0, 1, {4096, 0, 0}, {4096, 0, 0}},
            {"8 bit, chroma as big as luma, clear", 0, 0, 1, 1, {256, 3840, 0}, {256, 3840, 0}},
            {"8 bit, clear without a draw", 0, 0, 1, 0, {0, 4096, 0}, {0, 4096, 0}},
            {"10 bit, both planes", 1, 1, 0, 1, {1024, 0, 3072}, {1024, 0, 0}},
            {"10 bit, chroma as big as luma, clear", 1, 0, 1, 1, {256, 3840, 0}, {256, 3840, 0}},
        };
        for (unsigned i = 0; i < sizeof k / sizeof *k; i++)
            @autoreleasepool {
                const unsigned b = k[i].ten ? 2 : 1, half = SIZE / 2, side = k[i].plane ? half : SIZE,
                               drawn = !k[i].draws   ? 0
                                       : k[i].clears ? 16
                                                     : side;
                const MTLPixelFormat format[2] = {k[i].ten ? MTLPixelFormatR16Unorm : MTLPixelFormatR8Unorm,
                                                  k[i].ten ? MTLPixelFormatRG16Unorm
                                                           : MTLPixelFormatRG8Unorm};
                id<MTLRenderPipelineState> state =
                    pipeline(d, @"UberResampleLanczosFragmentYCbCr", format, 2);
                NEED(state);
                IOSurfaceRef io = IOSurfaceCreate((__bridge CFDictionaryRef) @{
                    (id)kIOSurfaceWidth : @(SIZE),
                    (id)kIOSurfaceHeight : @(SIZE),
                    (id)kIOSurfacePixelFormat : @(k[i].ten ? 'x420' : '420v'),
                    (id)kIOSurfacePlaneInfo : @[
                        @{
                            (id)kIOSurfacePlaneWidth : @(SIZE),
                            (id)kIOSurfacePlaneHeight : @(SIZE),
                            (id)kIOSurfacePlaneBytesPerElement : @(b),
                            (id)kIOSurfacePlaneBytesPerRow : @(SIZE * b)
                        },
                        @{
                            (id)kIOSurfacePlaneWidth : @(half),
                            (id)kIOSurfacePlaneHeight : @(half),
                            (id)kIOSurfacePlaneBytesPerElement : @(2 * b),
                            (id)kIOSurfacePlaneBytesPerRow : @(SIZE * b)
                        }
                    ]
                });
                NEED(io);
                IOSurfaceLock(io, 0, NULL);
                memset(IOSurfaceGetBaseAddress(io), BEFORE, IOSurfaceGetAllocSize(io));
                IOSurfaceUnlock(io, 0, NULL);
                t.pixelFormat = format[0], t.width = t.height = SIZE;
                id<MTLTexture> luma = [d newTextureWithDescriptor:t iosurface:io plane:0];
                t.pixelFormat = format[1], t.width = t.height = side;
                id<MTLTexture> chroma = k[i].plane ? [d newTextureWithDescriptor:t iosurface:io plane:1]
                                                   : [d newTextureWithDescriptor:t];
                NEED(luma && chroma);
                static uint8_t px[SIZE * SIZE * 4];
                memset(px, BEFORE, sizeof px);
                if (!k[i].plane)
                    [chroma replaceRegion:MTLRegionMake2D(0, 0, SIZE, SIZE)
                              mipmapLevel:0
                                withBytes:px
                              bytesPerRow:SIZE * 2 * b];

                MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
                r.colorAttachments[0].texture = luma, r.colorAttachments[1].texture = chroma;
                for (unsigned n = 0; n < 2; n++) {
                    r.colorAttachments[n].loadAction = k[i].clears ? MTLLoadActionClear : MTLLoadActionLoad;
                    r.colorAttachments[n].storeAction = MTLStoreActionStore;
                }
                r.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 0, 0);
                r.colorAttachments[1].clearColor = MTLClearColorMake(0, 1, 0, 0);
                static const uint8_t clear[2][2][4] = {{{255}, {0, 255}}, {{255, 255}, {0, 0, 255, 255}}};
                id<MTLCommandBuffer> c = [q commandBuffer];
                id<MTLRenderCommandEncoder> e = [c renderCommandEncoderWithDescriptor:r];
                if (k[i].draws) {
                    [e setRenderPipelineState:state];
                    for (unsigned n = 0; n < 4; n++) {
                        [e setVertexBuffer:zero offset:0 atIndex:n];
                        [e setFragmentBuffer:zero offset:0 atIndex:n];
                        [e setFragmentTexture:screen atIndex:n];
                    }
                    if (k[i].clears) [e setScissorRect:(MTLScissorRect){0, 0, 16, 16}];
                    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                }
                [e endEncoding];
                [c commit];
                [c waitUntilCompleted];

                uint64_t totals[8];
                web_jobs_totals(totals); /* the late jobs as well */
                IOSurfaceLock(io, kIOSurfaceLockReadOnly, NULL);
                const struct count l =
                    count(IOSurfaceGetBaseAddressOfPlane(io, 0), IOSurfaceGetBytesPerRowOfPlane(io, 0), SIZE,
                          b, clear[k[i].ten][0], drawn, side, k[i].clears);
                struct count h;
                if (k[i].plane)
                    h = count(IOSurfaceGetBaseAddressOfPlane(io, 1), IOSurfaceGetBytesPerRowOfPlane(io, 1),
                              side, 2 * b, clear[k[i].ten][1], drawn, side, k[i].clears);
                IOSurfaceUnlock(io, kIOSurfaceLockReadOnly, NULL);
                if (!k[i].plane) {
                    [chroma getBytes:px
                         bytesPerRow:SIZE * 2 * b
                          fromRegion:MTLRegionMake2D(0, 0, SIZE, SIZE)
                         mipmapLevel:0];
                    h = count(px, SIZE * 2 * b, SIZE, 2 * b, clear[k[i].ten][1], drawn, side, k[i].clears);
                }
                CHECK(!memcmp(&l, &k[i].luma, sizeof l),
                      "%s: luma %u drawn %u cleared %u kept, the M1: %u %u %u", k[i].what, l.drawn, l.cleared,
                      l.kept, k[i].luma.drawn, k[i].luma.cleared, k[i].luma.kept);
                CHECK(!memcmp(&h, &k[i].chroma, sizeof h),
                      "%s: chroma %u drawn %u cleared %u kept, the M1: %u %u %u", k[i].what, h.drawn,
                      h.cleared, h.kept, k[i].chroma.drawn, k[i].chroma.cleared, k[i].chroma.kept);
                CHECK(!totals[5], "%s: the model understood every job (%llu)", k[i].what, totals[5]);
                /* then SkyLight shrinks a chroma as big as luma into its plane, alone in a pass */
                if (!k[i].plane && k[i].draws) {
                    id<MTLRenderPipelineState> shrink =
                        pipeline(d, @"SimpleTextureFragmentUV", format + 1, 1);
                    NEED(shrink);
                    t.pixelFormat = format[1], t.width = t.height = half;
                    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
                    r.colorAttachments[0].texture = [d newTextureWithDescriptor:t iosurface:io plane:1];
                    r.colorAttachments[0].loadAction = MTLLoadActionLoad;
                    r.colorAttachments[0].storeAction = MTLStoreActionStore;
                    c = [q commandBuffer];
                    e = [c renderCommandEncoderWithDescriptor:r];
                    [e setRenderPipelineState:shrink];
                    [e setVertexBuffer:zero offset:0 atIndex:0];
                    [e setVertexBuffer:zero offset:0 atIndex:1];
                    [e setFragmentTexture:chroma atIndex:0];
                    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                    [e endEncoding];
                    [c commit];
                    [c waitUntilCompleted];
                    web_jobs_totals(totals);
                    IOSurfaceLock(io, kIOSurfaceLockReadOnly, NULL);
                    h = count(IOSurfaceGetBaseAddressOfPlane(io, 1), IOSurfaceGetBytesPerRowOfPlane(io, 1),
                              half, 2 * b, clear[k[i].ten][1], half, half, false);
                    IOSurfaceUnlock(io, kIOSurfaceLockReadOnly, NULL);
                    CHECK(h.drawn == half * half && !totals[5],
                          "%s: then shrunk into its plane, %u of %u drawn", k[i].what, h.drawn, half * half);
                }
                CFRelease(io);
            }
        printf("%s\n", fails ? "FAILED" : "PASSED");
        return fails ? 1 : 0;
    }
}
