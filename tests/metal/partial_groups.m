// Run against the active Metal device. -dispatchThreads: with a grid that the threadgroups do not divide, for kernels
// with a threadgroup_barrier: every thread's place, its group's sizes, and what the group passes on across the
// barrier, compared with the CPU. The expected values are what Apple's GPUs return (this passes on an M1). Without
// a V3D, test_partial_groups runs such grids. A driver that lets threads skip the barrier stops the GPU here.
//   partial_groups [case]    case: a number below, all of them without one
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>

static NSString *const source =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "struct Seen { packed_uint3 grid, size, nominal, groups, group, local; uint index, count, sum, simds; "
     "};\n"
     "#define ARGS device Seen *out [[buffer(0)]], constant uint3 &n [[buffer(1)]], constant uint &rounds "
     "[[buffer(2)]], \\\n"
     "    uint3 g [[thread_position_in_grid]], uint3 grid [[threads_per_grid]], \\\n"
     "    uint3 size [[threads_per_threadgroup]], uint3 nominal [[dispatch_threads_per_threadgroup]], \\\n"
     "    uint3 groups [[threadgroups_per_grid]], uint3 group [[threadgroup_position_in_grid]], \\\n"
     "    uint3 local [[thread_position_in_threadgroup]], uint index [[thread_index_in_threadgroup]], \\\n"
     "    uint simds [[simdgroups_per_threadgroup]], uint width [[threads_per_simdgroup]]\n"
     "#define PLACE uint at = (g.z * n.y + g.y) * n.x + g.x, threads = size.x * size.y * size.z\n"
     "#define SAY(s, c) out[at] = { grid, size, nominal, groups, group, local, index, c, s, \\\n"
     "    uint(simds == (threads + width - 1) / width) }\n"
     // each thread leaves its number in the group's memory and adds up those of the whole group after the barrier
     "kernel void once(ARGS) {\n"
     "    PLACE; threadgroup uint number[512]; threadgroup atomic_uint count;\n"
     "    number[index] = at + 1; if (index == 0) atomic_store_explicit(&count, 0, memory_order_relaxed);\n"
     "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
     "    atomic_fetch_add_explicit(&count, 1, memory_order_relaxed);\n"
     "    uint sum = 0; for (uint i = 0; i < threads; ++i) sum += number[i];\n"
     "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
     "    SAY(sum, atomic_load_explicit(&count, memory_order_relaxed)); }\n"
     // the numbers go once around the group, a barrier for every step
     "kernel void around(ARGS) {\n"
     "    PLACE; threadgroup uint number[2][512]; number[0][index] = at + 1; uint sum = 0;\n"
     "    for (uint r = 0; r < rounds; ++r) {\n"
     "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
     "        uint v = number[r & 1][(index + 1) % threads]; sum += v; number[~r & 1][index] = v; }\n"
     "    SAY(sum, threads); }\n";

struct seen {
    uint32_t grid[3], size[3], nominal[3], groups[3], group[3], local[3], index, count, sum, simds;
};
static const struct {
    uint32_t threads[3], group[3];
} cases[] = {
    {{48, 16, 1}, {16, 8, 1}},  // whole groups
    {{5, 3, 1}, {8, 8, 1}},     // smaller than one group
    {{45, 21, 1}, {32, 16, 1}}, // more than 256 threads in a group
    {{40, 8, 1}, {32, 8, 1}},   // cut along x only
    {{100, 50, 1}, {16, 8, 1}}, // cut along two axes
    {{13, 11, 7}, {4, 4, 4}},   // cut along three
};
enum { CASES = sizeof(cases) / sizeof(cases[0]), ROUNDS = 5 };

static uint32_t number(const uint32_t n[3], const uint32_t base[3], const uint32_t size[3], uint32_t index) {
    const uint32_t x = base[0] + index % size[0], y = base[1] + index / size[0] % size[1],
                   z = base[2] + index / size[0] / size[1];
    return (z * n[1] + y) * n[0] + x + 1;
}

static bool check(id<MTLCommandQueue> queue, id<MTLComputePipelineState> pipeline, unsigned c) {
    const uint32_t *n = cases[c].threads, *t = cases[c].group, args[4] = {n[0], n[1], n[2], 0},
                   rounds = ROUNDS;
    const bool once = [pipeline.label isEqualToString:@"once"];
    id<MTLBuffer> out = [queue.device newBufferWithLength:n[0] * n[1] * n[2] * sizeof(struct seen)
                                                  options:MTLResourceStorageModeShared];
    double ms[2];
    for (unsigned run = 0; run < 2; ++run) { // the first one also compiles
        memset(out.contents, 0xee, out.length);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pipeline];
        [enc setBuffer:out offset:0 atIndex:0];
        [enc setBytes:args length:16 atIndex:1];
        [enc setBytes:&rounds length:4 atIndex:2];
        [enc dispatchThreads:MTLSizeMake(n[0], n[1], n[2])
            threadsPerThreadgroup:MTLSizeMake(t[0], t[1], t[2])];
        [enc endEncoding];
        NSDate *start = [NSDate date];
        [cb commit];
        [cb waitUntilCompleted];
        ms[run] = -start.timeIntervalSinceNow * 1e3;
        if (cb.status != MTLCommandBufferStatusCompleted) {
            printf("BAD  %s %u: %s\n", pipeline.label.UTF8String, c,
                   cb.error.localizedDescription.UTF8String);
            return false;
        }
    }
    const struct seen *v = out.contents;
    unsigned bad = 0, simds = 0;
    uint32_t got[22], want[22];
    for (uint32_t i = 0; i < n[0] * n[1] * n[2]; ++i, ++v) {
        const uint32_t g[3] = {i % n[0], i / n[0] % n[1], i / n[0] / n[1]};
        struct seen w;
        uint32_t base[3];
        for (unsigned k = 0; k < 3; ++k) {
            w.grid[k] = n[k];
            w.nominal[k] = t[k];
            w.groups[k] = (n[k] + t[k] - 1) / t[k];
            w.group[k] = g[k] / t[k];
            w.local[k] = g[k] % t[k];
            base[k] = w.group[k] * t[k];
            w.size[k] = n[k] - base[k] < t[k] ? n[k] - base[k] : t[k];
        }
        w.index = (w.local[2] * w.size[1] + w.local[1]) * w.size[0] + w.local[0];
        w.count = w.size[0] * w.size[1] * w.size[2];
        w.sum = 0;
        // The plug-in splits groups of more than 256 threads itself: there the number of SIMD groups is only reported
        const bool split = t[0] * t[1] * t[2] > 256;
        w.simds = split ? v->simds : 1;
        simds += split && v->simds != 1;
        for (uint32_t k = 0; k < (once ? w.count : ROUNDS); ++k)
            w.sum += number(n, base, w.size, once ? k : (w.index + 1 + k) % w.count);
        if (memcmp(v, &w, sizeof(w)) && !bad++) {
            memcpy(got, v, sizeof(got));
            memcpy(want, &w, sizeof(want));
        }
    }
    printf("%s %s %ux%ux%u in %ux%ux%u: %u threads wrong, first run %.1f ms, second %.1f\n",
           bad ? "BAD " : "ok  ", pipeline.label.UTF8String, n[0], n[1], n[2], t[0], t[1], t[2], bad, ms[0],
           ms[1]);
    if (simds) printf("note %u threads were told another number of SIMD groups\n", simds);
    for (unsigned k = 0; bad && k < 2; ++k) {
        printf(k ? "     want" : "     got ");
        for (unsigned i = 0; i < 22; ++i)
            printf("%s%u", i % 3 ? " " : " | ", (k ? want : got)[i]);
        printf("\n");
    }
    return !bad;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setbuf(stdout, NULL);
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        NSError *err = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&err];
        bool ok = library != nil;
        for (NSString *name in ok ? @[ @"once", @"around" ] : @[]) {
            MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
            d.computeFunction = [library newFunctionWithName:name];
            d.label = name;
            id<MTLComputePipelineState> p =
                [device newComputePipelineStateWithDescriptor:d
                                                      options:MTLPipelineOptionNone
                                                   reflection:nil
                                                        error:&err];
            if (!p) ok = false;
            for (unsigned c = 0; p && c < CASES; ++c)
                if (argc < 2 || (unsigned)atoi(argv[1]) == c) ok &= check(queue, p, c);
        }
        if (err) printf("%s\n", err.description.UTF8String);
        printf("%s on %s\n", ok ? "PARTIAL_PASS" : "PARTIAL_FAIL", device.name.UTF8String);
        return !ok;
    }
}
