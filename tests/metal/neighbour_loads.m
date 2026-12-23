// Run against the active Metal device. Loads at i - 1, i and i + 1 of bytes and of 16 bits, with i from 1 up and
// near the buffer's end, compared with the CPU. A compiler that joins them must not take i - 1 for an offset of
// 4 GiB. Without a V3D, test_kernel_values runs the same kernels (tests/graphics/air-unit/neighbours.ll).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>

static NSString *const source =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "#define ARGS device uint4 *out [[buffer(0)]], const device T *in [[buffer(1)]], \\\n"
     "    const device uint *at [[buffer(2)]], uint g [[thread_position_in_grid]]\n"
     "template <typename T> kernel void index_form(ARGS) {\n"
     "    uint i = at[g]; out[g] = uint4(in[i - 1], in[i], in[i + 1], 0); }\n"
     "template <typename T> kernel void pointer_form(ARGS) {\n"
     "    const device T *p = in + at[g]; out[g] = uint4(p[-1], p[0], p[1], 0); }\n"
     "template <typename T> kernel void word_form(ARGS) {\n"
     "    const device T *p = in + at[g] * 4; out[g] = uint4(p[-1], p[0], p[1], p[2] | uint(p[3]) << 16); }\n"
     "#define FORM(name, form, T) template [[host_name(name)]] kernel void \\\n"
     "    form<T>(device uint4 *, const device T *, const device uint *, uint);\n"
     "FORM(\"index_byte\", index_form, uchar) FORM(\"index_short\", index_form, ushort)\n"
     "FORM(\"pointer_byte\", pointer_form, uchar) FORM(\"pointer_short\", pointer_form, ushort)\n"
     "FORM(\"word_byte\", word_form, uchar) FORM(\"word_short\", word_form, ushort)\n";

enum { THREADS = 64, BYTES = 4096 };

static bool check(id<MTLCommandQueue> queue, id<MTLLibrary> library, NSString *name) {
    const uint32_t bytes = [name hasSuffix:@"short"] ? 2 : 1, count = BYTES / bytes;
    const bool words = [name hasPrefix:@"word"];
    const uint32_t last = words ? count / 4 - 1 : count - 2;
    id<MTLDevice> device = queue.device;
    NSError *err = nil;
    id<MTLComputePipelineState> pipeline =
        [device newComputePipelineStateWithFunction:[library newFunctionWithName:name] error:&err];
    if (!pipeline) {
        NSLog(@"%@: %@", name, err);
        return false;
    }
    id<MTLBuffer> out = [device newBufferWithLength:THREADS * 16 options:MTLResourceStorageModeShared];
    id<MTLBuffer> in = [device newBufferWithLength:BYTES options:MTLResourceStorageModeShared];
    id<MTLBuffer> at = [device newBufferWithLength:THREADS * 4 options:MTLResourceStorageModeShared];
    uint32_t *index = at.contents;
    memset(out.contents, 0xee, out.length);
    for (uint32_t i = 0; i < BYTES; ++i) ((uint8_t *)in.contents)[i] = i * 2654435761u >> 24;
    for (uint32_t i = 0; i < THREADS; ++i) index[i] = i < THREADS / 2 ? 1 + i : last - (THREADS - 1 - i);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pipeline];
    [enc setBuffer:out offset:0 atIndex:0];
    [enc setBuffer:in offset:0 atIndex:1];
    [enc setBuffer:at offset:0 atIndex:2];
    [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(THREADS, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        NSLog(@"%@: dispatch failed %@", name, cb.error);
        return false;
    }
    unsigned bad = 0;
    for (uint32_t t = 0; t < THREADS; ++t) {
        const uint32_t i = index[t] * (words ? 4 : 1), *got = (const uint32_t *)out.contents + 4 * t;
        uint32_t e[5] = {0};
        for (unsigned k = 0; k < (words ? 5 : 3); ++k)
            memcpy(&e[k], (const uint8_t *)in.contents + (i - 1 + k) * bytes, bytes);
        const uint32_t want[4] = {e[0], e[1], e[2], e[3] | e[4] << 16};
        if (memcmp(got, want, sizeof(want)) && !bad++)
            printf("%s around element %u of %u: %x %x %x %x, want %x %x %x %x\n", name.UTF8String, i, count, got[0],
                   got[1], got[2], got[3], want[0], want[1], want[2], want[3]);
    }
    printf("%s: %u of %u wrong\n", name.UTF8String, bad, THREADS);
    return !bad;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSError *err = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&err];
        if (!library) {
            NSLog(@"library %@", err);
            return 1;
        }
        id<MTLCommandQueue> queue = [device newCommandQueue];
        bool ok = true;
        for (NSString *name in
             @[ @"index_byte", @"index_short", @"pointer_byte", @"pointer_short", @"word_byte", @"word_short" ])
            ok &= check(queue, library, name);
        printf("%s on %s\n", ok ? "PASSED" : "FAILED", device.name.UTF8String);
        return !ok;
    }
}
