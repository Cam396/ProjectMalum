// past_end: the GPU uses the last bytes of buffers with nothing mapped behind them, in compute, in drawing and in
// copies to a texture. It reads a little past the end on its own, so a job fails if no page is there.
//   clang -fobjc-arc -framework Metal -framework Foundation -framework CoreGraphics past_end.m -o past_end
//   ./past_end [rounds]       (past_end.metal in the current folder)
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>

enum { kKept = 32, kThreads = 64, kSide = 16 };
static id<MTLDevice> dev(void) {
    const char *c = getenv("CAND");
    if (c && !dlopen(c, RTLD_NOW)) { printf("%s\n", dlerror()); exit(1); }
    NSArray *a = MTLCopyAllDevices();
    id<MTLDevice> d = MTLCreateSystemDefaultDevice();
    return d ?: a.firstObject;
}
static uint32_t word(unsigned buffer, unsigned at) { return (buffer + 1u) * 2654435761u + at; }

int main(int argc, char **argv) { @autoreleasepool {
    const int rounds = argc > 1 ? atoi(argv[1]) : 1;
    id<MTLDevice> d = dev();
    id<MTLCommandQueue> q = [d newCommandQueue];
    NSError *e = nil;
    NSString *text = [NSString stringWithContentsOfFile:@"past_end.metal" encoding:NSUTF8StringEncoding error:nil];
    id<MTLLibrary> l = text ? [d newLibraryWithSource:text options:nil error:&e] : nil;
    if (!l) { printf("library: %s\n", text ? e.description.UTF8String : "no past_end.metal here"); return 1; }
    id<MTLComputePipelineState> compute =
        [d newComputePipelineStateWithFunction:[l newFunctionWithName:@"last_compute"] error:&e];
    MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
    rd.vertexFunction = [l newFunctionWithName:@"whole"];
    rd.fragmentFunction = [l newFunctionWithName:@"last_fragment"];
    rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Uint;
    id<MTLRenderPipelineState> draw = [d newRenderPipelineStateWithDescriptor:rd error:&e];
    if (!compute || !draw) { printf("pipeline: %s\n", e.description.UTF8String); return 1; }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Uint
                                                                                  width:kSide height:kSide mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [d newTextureWithDescriptor:td];

    // 16 KiB leaves room behind the buffer in its 64 KiB of GPU addresses, the other two fill them
    const unsigned side[] = {64, 128, 256};
    int bad = 0;
    for (int round = 0; round < rounds; ++round)
        for (int s = 0; s < 3; ++s) @autoreleasepool {
            const NSUInteger row = side[s] * 4u, length = row * side[s];
            const unsigned words = (unsigned)(length / 4u);
            const uint32_t at = words / 4u - 1u;
            // every second buffer goes away again, so that the address behind the others is free
            NSMutableArray<id<MTLBuffer>> *kept = [NSMutableArray new];
            @autoreleasepool {
                NSMutableArray *between = [NSMutableArray new];
                for (unsigned i = 0; i < 2u * kKept; ++i) {
                    id<MTLBuffer> b = [d newBufferWithLength:length options:MTLResourceStorageModeShared];
                    if (!b) { printf("no buffer\n"); return 1; }
                    [i % 2u ? between : (NSMutableArray *)kept addObject:b];
                }
            }
            td.pixelFormat = MTLPixelFormatRGBA8Unorm;
            td.width = td.height = side[s];
            td.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> copy = [d newTextureWithDescriptor:td];
            id<MTLBuffer> back = [d newBufferWithLength:length + 65536u options:MTLResourceStorageModeShared];
            int failed[3] = {0}, wrong[3] = {0};
            for (unsigned i = 0; i < kKept; ++i) @autoreleasepool {
                uint32_t *in = kept[i].contents, *out = back.contents;
                for (unsigned w = 0; w < words; ++w) in[w] = word(i, w);
                for (int kind = 0; kind < 3; ++kind) @autoreleasepool {
                    memset(out, 0xa5, back.length);
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    unsigned count = 0; // results: the last element over and over, or the whole buffer
                    if (kind == 0) {
                        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                        [ce setComputePipelineState:compute];
                        [ce setBuffer:kept[i] offset:0 atIndex:0];
                        [ce setBytes:&at length:4 atIndex:1];
                        [ce setBuffer:back offset:0 atIndex:2];
                        [ce dispatchThreads:MTLSizeMake(kThreads, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
                        [ce endEncoding];
                        count = kThreads * 4u;
                    } else if (kind == 1) {
                        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                        rp.colorAttachments[0].texture = target;
                        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
                        [re setRenderPipelineState:draw];
                        [re setFragmentBuffer:kept[i] offset:0 atIndex:0];
                        [re setFragmentBytes:&at length:4 atIndex:1];
                        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                        [re endEncoding];
                        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
                        [be copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                                 sourceSize:MTLSizeMake(kSide, kSide, 1) toBuffer:back destinationOffset:0
                            destinationBytesPerRow:kSide * 16u destinationBytesPerImage:kSide * kSide * 16u];
                        [be endEncoding];
                        count = kSide * kSide * 4u;
                    } else {
                        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
                        [be copyFromBuffer:kept[i] sourceOffset:0 sourceBytesPerRow:row sourceBytesPerImage:length
                                sourceSize:MTLSizeMake(side[s], side[s], 1) toTexture:copy destinationSlice:0
                          destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
                        [be copyFromTexture:copy sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                                 sourceSize:MTLSizeMake(side[s], side[s], 1) toBuffer:back destinationOffset:0
                            destinationBytesPerRow:row destinationBytesPerImage:length];
                        [be endEncoding];
                        count = words;
                    }
                    [cb commit];
                    [cb waitUntilCompleted];
                    if (cb.status != MTLCommandBufferStatusCompleted) { ++failed[kind]; continue; }
                    for (unsigned w = 0; w < count; ++w)
                        if (out[w] != word(i, kind == 2 ? w : at * 4u + w % 4u)) { ++wrong[kind]; break; }
                }
            }
            printf("%4lu KiB, %d buffers: failed/wrong compute %d/%d, draw %d/%d, copy %d/%d\n",
                   (unsigned long)length >> 10, kKept, failed[0], wrong[0], failed[1], wrong[1], failed[2], wrong[2]);
            for (int k = 0; k < 3; ++k) bad += failed[k] + wrong[k];
        }
    printf(bad ? "FAILED %d of %d\n" : "ok\n", bad, rounds * 3 * 3 * kKept);
    return bad != 0;
} }
