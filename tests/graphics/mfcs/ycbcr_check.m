// ycbcr_check <mfcs_ycbcr.metal>: what the plug-in's kernels write into the two planes of a Y'CbCr surface, against
// what this Mac's GPU stores when it draws the same picture into the same surface itself. Every surface format and
// matrix, colours outside 0..1, a part drawn at odd edges, and a draw that blends with what is there.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include "ycbcr_target.h"
enum { W = 62, H = 32 };
static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static float picture[H][W][4];
static bool inside(int x, int y, MTLScissorRect r) {
    return x >= (int)r.x && y >= (int)r.y && x < (int)(r.x + r.width) && y < (int)(r.y + r.height);
}
static IOSurfaceRef surface(const struct malum_ycbcr_format *f, const char *matrix) {
    const int b = f->ten ? 2 : 1, w = W / f->across, h = H / f->down;
    IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef) @{
        (id)kIOSurfaceWidth : @(W),
        (id)kIOSurfaceHeight : @(H),
        (id)kIOSurfacePixelFormat : @(f->surface),
        (id)kIOSurfacePlaneInfo : @[
            @{
                (id)kIOSurfacePlaneWidth : @(W),
                (id)kIOSurfacePlaneHeight : @(H),
                (id)kIOSurfacePlaneBytesPerElement : @(b),
                (id)kIOSurfacePlaneBytesPerRow : @(256)
            },
            @{
                (id)kIOSurfacePlaneWidth : @(w),
                (id)kIOSurfacePlaneHeight : @(h),
                (id)kIOSurfacePlaneBytesPerElement : @(2 * b),
                (id)kIOSurfacePlaneBytesPerRow : @(256)
            }
        ]
    });
    if (matrix) IOSurfaceSetValue(s, CFSTR("IOSurfaceYCbCrMatrix"), (__bridge CFStringRef) @(matrix));
    return s;
}
static void *plane(IOSurfaceRef s, int p) {
    return IOSurfaceGetBaseAddressOfPlane(s, p);
}
/* The samples before a draw. Two things differ and are left out: an Apple GPU limits old colours RGB cannot show,
 * and smooths old chroma between samples when it loads it, while the kernels keep each sample as it is. So the old
 * chroma is even here, and its colours are ones RGB can show. */
static void before(IOSurfaceRef s, const struct malum_ycbcr_format *f) {
    IOSurfaceLock(s, 0, NULL);
    for (int p = 0; p < 2; p++)
        for (int y = 0; y < (p ? H / f->down : H); y++)
            for (int x = 0; x < (p ? 2 * W / f->across : W); x++) {
                const int v = p ? 112 + (x & 1) * 27 : 100 + (x * 7 + y * 11) % 50;
                if (f->ten)
                    ((uint16_t *)((uint8_t *)plane(s, p) + y * 256))[x] =
                        (uint16_t)((v * 4 + (p ? 0 : x & 3)) << 6);
                else
                    ((uint8_t *)plane(s, p))[y * 256 + x] = (uint8_t)v;
            }
    IOSurfaceUnlock(s, 0, NULL);
}
static void run(id<MTLCommandBuffer> c) {
    [c commit];
    [c waitUntilCompleted];
    if (c.status != MTLCommandBufferStatusCompleted) {
        printf("FAIL %s\n", c.error.description.UTF8String);
        exit(1);
    }
}
static id<MTLTexture> source(void) {
    MTLTextureDescriptor *t =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                           width:W
                                                          height:H
                                                       mipmapped:NO];
    id<MTLTexture> x = [dev newTextureWithDescriptor:t];
    [x replaceRegion:MTLRegionMake2D(0, 0, W, H)
         mipmapLevel:0
           withBytes:picture
         bytesPerRow:sizeof picture[0]];
    return x;
}
/* 'picture', within 'part', into 'target': replacing what is there, or over it by its alpha */
static void draw(id<MTLLibrary> lib, id<MTLTexture> target, MTLScissorRect part, bool blend, bool marks) {
    NSError *e = nil;
    MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
    p.vertexFunction = [lib newFunctionWithName:@"whole"];
    p.fragmentFunction = [lib newFunctionWithName:@"pixels"];
    p.colorAttachments[0].pixelFormat = target.pixelFormat;
    p.colorAttachments[0].blendingEnabled = blend;
    p.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    p.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    p.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    id<MTLRenderPipelineState> s = [dev newRenderPipelineStateWithDescriptor:p error:&e];
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
    r.colorAttachments[0].texture = target;
    r.colorAttachments[0].loadAction = marks ? MTLLoadActionClear : MTLLoadActionLoad;
    r.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, -65504);
    r.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> c = [queue commandBuffer];
    id<MTLRenderCommandEncoder> n = [c renderCommandEncoderWithDescriptor:r];
    if (part.width) {
        [n setRenderPipelineState:s];
        [n setScissorRect:part];
        [n setFragmentTexture:source() atIndex:0];
        [n drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    [n endEncoding];
    run(c);
}
static void kernel(id<MTLComputePipelineState> k, id<MTLBuffer> rgb, __strong id<MTLBuffer> *planes,
                   const struct malum_ycbcr_planes *p, MTLSize threads) {
    id<MTLCommandBuffer> c = [queue commandBuffer];
    id<MTLComputeCommandEncoder> n = [c computeCommandEncoder];
    [n setComputePipelineState:k];
    [n setBuffer:rgb offset:0 atIndex:0];
    [n setBuffer:planes[0] offset:0 atIndex:1];
    [n setBuffer:planes[1] offset:0 atIndex:2];
    [n setBytes:p length:sizeof *p atIndex:3];
    [n dispatchThreads:threads threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [n endEncoding];
    run(c);
}
int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 2) return 2;
        NSError *e = nil;
        dev = MTLCreateSystemDefaultDevice();
        queue = [dev newCommandQueue];
        NSString *text = [NSString stringWithContentsOfFile:@(argv[1])
                                                   encoding:NSUTF8StringEncoding
                                                      error:&e];
        id<MTLLibrary> kernels = text ? [dev newLibraryWithSource:text options:nil error:&e] : nil;
        id<MTLLibrary> lib =
            [dev newLibraryWithSource:
                     @"#include <metal_stdlib>\n"
                      "using namespace metal;\n"
                      "vertex float4 whole(uint i [[vertex_id]]) {\n"
                      "    return float4(i & 1 ? 3 : -1, i & 2 ? 3 : -1, 0, 1);\n"
                      "}\n"
                      "fragment float4 pixels(float4 p [[position]], texture2d<float> t [[texture(0)]]) {\n"
                      "    return t.read(uint2(p.xy));\n"
                      "}\n"
                              options:nil
                                error:&e];
        id<MTLComputePipelineState> store =
            [dev newComputePipelineStateWithFunction:[kernels newFunctionWithName:@"malum_store_ycbcr"]
                                               error:&e];
        id<MTLComputePipelineState> load =
            [dev newComputePipelineStateWithFunction:[kernels newFunctionWithName:@"malum_load_ycbcr"]
                                               error:&e];
        if (!store || !load || !lib) {
            printf("FAIL %s\n", e.description.UTF8String);
            return 1;
        }
        static const char *const matrices[] = {NULL, "ITU_R_601_4", "ITU_R_709_2", "SMPTE_240M_1995",
                                               "ITU_R_2020"};
        static const char *const cases[] = {"whole", "part", "over", "nothing"};
        int fails = 0;
        for (unsigned i = 0; i < sizeof malum_ycbcr_formats / sizeof *malum_ycbcr_formats; i++) {
            const struct malum_ycbcr_format *f = &malum_ycbcr_formats[i];
            long samples = 0, off = 0, worst = 0, touched = 0;
            for (unsigned m = 0; m < 5; m++)
                for (unsigned k = 0; k < 4; k++)
                    @autoreleasepool {
                        const bool blend = k == 2;
                        const MTLScissorRect part = k == 1   ? (MTLScissorRect){5, 3, 33, 17}
                                                    : k == 3 ? (MTLScissorRect){0, 0, 0, 0}
                                                             : (MTLScissorRect){0, 0, W, H};
                        /* colours outside 0..1 too, but not where they blend: an Apple GPU limits them before,
                         * the half floats after */
                        srand48(1 + m * 4 + k);
                        for (int y = 0; y < H; y++)
                            for (int x = 0; x < W; x++)
                                for (int c = 0; c < 4; c++)
                                    picture[y][x][c] = (float)(c == 3            ? (blend ? drand48() : 1)
                                                               : y < 24 || blend ? drand48()
                                                                                 : drand48() * 1.6 - 0.3);
                        IOSurfaceRef want = surface(f, matrices[m]), got = surface(f, matrices[m]);
                        before(want, f), before(got, f);
                        MTLTextureDescriptor *t =
                            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)f->metal
                                                                               width:W
                                                                              height:H
                                                                           mipmapped:NO];
                        t.usage = MTLTextureUsageRenderTarget;
                        id<MTLTexture> native = [dev newTextureWithDescriptor:t iosurface:want plane:0];
                        if (!native) {
                            printf("FAIL no target of this format here\n");
                            return 1;
                        }
                        draw(lib, native, part, blend, false);

                        const size_t row = 512;
                        id<MTLBuffer> rgb = [dev newBufferWithLength:row * H
                                                             options:MTLResourceStorageModeShared];
                        t.pixelFormat = MTLPixelFormatRGBA16Float;
                        t.storageMode = MTLStorageModeShared;
                        id<MTLTexture> half4 = [rgb newTextureWithDescriptor:t offset:0 bytesPerRow:row];
                        id<MTLBuffer> planes[2];
                        IOSurfaceLock(got, 0, NULL);
                        for (int p = 0; p < 2; p++)
                            planes[p] = [dev newBufferWithBytes:plane(got, p)
                                                         length:(p ? H / f->down : H) * 256
                                                        options:MTLResourceStorageModeShared];
                        const struct malum_ycbcr_planes p =
                            malum_ycbcr_planes(f, matrices[m], W, H, (uint32_t)row, 256, 256);
                        if (blend) { /* marked, then filled from the planes, then drawn over */
                            draw(lib, half4, (MTLScissorRect){0, 0, 0, 0}, false, true);
                            kernel(load, rgb, planes, &p, MTLSizeMake(W, H, 1));
                        }
                        draw(lib, half4, part, blend, !blend);
                        kernel(store, rgb, planes, &p, MTLSizeMake((W + 3) / 4, H / f->down, 1));
                        for (int q = 0; q < 2; q++)
                            memcpy(plane(got, q), planes[q].contents, planes[q].length);
                        IOSurfaceLock(want, kIOSurfaceLockReadOnly, NULL);
                        long bad = 0, most = 0;
                        for (int q = 0; q < 2; q++)
                            for (int y = 0; y < (q ? H / f->down : H); y++)
                                for (int x = 0; x < (q ? 2 * W / f->across : W); x++) {
                                    const size_t at = y * 256 + x * (f->ten ? 2 : 1);
                                    const uint8_t *a = (uint8_t *)plane(want, q) + at,
                                                  *b = (uint8_t *)plane(got, q) + at;
                                    int u = *a, v = *b;
                                    if (f->ten) {
                                        u = *(const uint16_t *)a, v = *(const uint16_t *)b;
                                        if (v & 63) bad += 1000;
                                        u >>= 6, v >>= 6;
                                    }
                                    const long d = labs((long)u - v);
                                    /* what nothing was drawn into keeps its bits here; an Apple GPU loads and
                                     * stores whole tiles, which can move such a sample by a step */
                                    const int cx = q ? x / 2 * f->across : x, cy = q ? y * f->down : y;
                                    bool any = false;
                                    for (int j = 0; j < (q ? f->down : 1); j++)
                                        for (int n = 0; n < (q ? f->across : 1); n++)
                                            any |= inside(cx + n, cy + j, part);
                                    if (!any) {
                                        const int s = q ? 112 + (x & 1) * 27 : 100 + (x * 7 + y * 11) % 50;
                                        touched += v != (f->ten ? s * 4 + (q ? 0 : x & 3) : s);
                                        continue;
                                    }
                                    samples++, off += d != 0;
                                    if (d > most) most = d;
                                }
                        IOSurfaceUnlock(want, kIOSurfaceLockReadOnly, NULL);
                        IOSurfaceUnlock(got, 0, NULL);
                        if (most > worst) worst = most;
                        if (bad || most > (blend && f->ten ? 2 : 1)) {
                            fails++;
                            printf("FAIL format %u.%u, %s, %s: %ld off\n", i, f->metal,
                                   matrices[m] ?: "no matrix", cases[k], most);
                        }
                        CFRelease(want), CFRelease(got);
                    }
            printf("%c%c%c%c pf %u: %ld samples, %.2f%% differ, by at most %ld; %ld changed where nothing "
                   "was drawn\n",
                   (int)(f->surface >> 24 & 255), (int)(f->surface >> 16 & 255), (int)(f->surface >> 8 & 255),
                   (int)(f->surface & 255), f->metal, samples, 100.0 * off / samples, worst, touched);
            fails += touched != 0;
        }
        printf("%s\n", fails ? "FAILED" : "PASSED");
        return fails != 0;
    }
}
