// What a kernel sees of its grid when the grid doesn't divide into threadgroups: threads_per_grid,
// threads_per_threadgroup, dispatch_threads_per_threadgroup and the thread's own positions, for
// -dispatchThreads:, -dispatchThreadgroups: and the indirect dispatch. The expected values are what
// Apple's GPUs return (this program passes on an M1).
// clang -O2 -fobjc-arc -framework Metal -framework Foundation grid_size.m -o grid_size
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

static NSString *const kSource =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "struct Seen { packed_uint3 grid, size, nominal, groups, local; uint index; };\n"
     "kernel void seen(device Seen *out [[buffer(0)]], constant uint3 &n [[buffer(1)]],\n"
     "    uint3 g [[thread_position_in_grid]], uint3 grid [[threads_per_grid]],\n"
     "    uint3 size [[threads_per_threadgroup]], uint3 nominal [[dispatch_threads_per_threadgroup]],\n"
     "    uint3 groups [[threadgroups_per_grid]], uint3 local [[thread_position_in_threadgroup]],\n"
     "    uint index [[thread_index_in_threadgroup]]) {\n"
     "  out[(g.z * n.y + g.y) * n.x + g.x] = { grid, size, nominal, groups, local, index };\n}\n"
     // only the grid's size: the threadgroup may be split freely; 16-bit, two components
     "kernel void only_grid(device uint *out [[buffer(0)]], constant uint3 &n [[buffer(1)]],\n"
     "    ushort2 g [[thread_position_in_grid]], ushort2 grid [[threads_per_grid]]) {\n"
     "  out[g.y * n.x + g.x] = grid.y << 16 | grid.x;\n}\n"
     "kernel void only_grid1(device uint *out [[buffer(0)]], uint g [[thread_position_in_grid]],\n"
     "    uint grid [[threads_per_grid]]) { out[g] = grid; }\n";

struct seen {
    uint32_t grid[3], size[3], nominal[3], groups[3], local[3], index;
};
enum how { THREADS, GROUPS, INDIRECT };
static const char *const kHow[] = {"dispatchThreads", "dispatchThreadgroups", "indirect"};
static id<MTLDevice> gDevice;
static id<MTLCommandQueue> gQueue;
static int gBad;

static id<MTLBuffer> run(id<MTLComputePipelineState> pso, enum how how, MTLSize amount, MTLSize tg,
                         const uint32_t n[4], size_t stride) {
    id<MTLBuffer> out = [gDevice newBufferWithLength:n[0] * n[1] * n[2] * stride
                                             options:MTLResourceStorageModeShared];
    memset(out.contents, 0xee, out.length);
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:pso];
    [e setBuffer:out offset:0 atIndex:0];
    [e setBytes:n length:16 atIndex:1];
    if (how == THREADS) {
        [e dispatchThreads:amount threadsPerThreadgroup:tg];
    } else if (how == GROUPS) {
        [e dispatchThreadgroups:amount threadsPerThreadgroup:tg];
    } else {
        const uint32_t args[4] = {0, (uint32_t)amount.width, (uint32_t)amount.height, (uint32_t)amount.depth};
        id<MTLBuffer> ib = [gDevice newBufferWithBytes:args length:16 options:MTLResourceStorageModeShared];
        [e dispatchThreadgroupsWithIndirectBuffer:ib indirectBufferOffset:4 threadsPerThreadgroup:tg];
    }
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status == MTLCommandBufferStatusCompleted) return out;
    printf("BAD  %s: %s\n", kHow[how], cb.error.localizedDescription.UTF8String);
    gBad = 1;
    return nil;
}

static void check(id<MTLComputePipelineState> pso, enum how how, MTLSize amount, MTLSize tg) {
    const uint32_t t[3] = {(uint32_t)tg.width, (uint32_t)tg.height, (uint32_t)tg.depth};
    const uint32_t a[3] = {(uint32_t)amount.width, (uint32_t)amount.height, (uint32_t)amount.depth};
    uint32_t n[4] = {0}, groups[3];
    for (int i = 0; i < 3; ++i) {
        n[i] = how == THREADS ? a[i] : a[i] * t[i];
        groups[i] = (n[i] + t[i] - 1) / t[i];
    }
    id<MTLBuffer> out = run(pso, how, amount, tg, n, sizeof(struct seen));
    if (!out) return;
    const struct seen *v = out.contents;
    unsigned bad[6] = {0};
    struct seen first = {0}, wanted = {0};
    int any = 0;
    for (uint32_t z = 0; z < n[2]; ++z)
        for (uint32_t y = 0; y < n[1]; ++y)
            for (uint32_t x = 0; x < n[0]; ++x, ++v) {
                const uint32_t g[3] = {x, y, z};
                struct seen w;
                for (int i = 0; i < 3; ++i) {
                    const uint32_t left = n[i] - g[i] / t[i] * t[i];
                    w.grid[i] = n[i];
                    w.size[i] = left < t[i] ? left : t[i]; // the last group of a row is smaller
                    w.nominal[i] = t[i];
                    w.groups[i] = groups[i];
                    w.local[i] = g[i] % t[i];
                }
                w.index = (w.local[2] * w.size[1] + w.local[1]) * w.size[0] + w.local[0];
                if (!memcmp(v, &w, sizeof w)) continue;
                if (!any++) first = *v, wanted = w;
                bad[0] += !!memcmp(v->grid, w.grid, 12);
                bad[1] += !!memcmp(v->size, w.size, 12);
                bad[2] += !!memcmp(v->nominal, w.nominal, 12);
                bad[3] += !!memcmp(v->groups, w.groups, 12);
                bad[4] += !!memcmp(v->local, w.local, 12);
                bad[5] += v->index != w.index;
            }
    printf("%s %s %ux%ux%u in %ux%ux%u", any ? "BAD " : "ok  ", kHow[how], a[0], a[1], a[2], t[0], t[1],
           t[2]);
    if (any) {
        gBad = 1;
        printf(": wrong threads: grid %u, size %u, nominal %u, groups %u, local %u, index %u\n", bad[0],
               bad[1], bad[2], bad[3], bad[4], bad[5]);
        const uint32_t *f = (const uint32_t *)&first, *w = (const uint32_t *)&wanted;
        for (int k = 0; k < 2; ++k, f = w) {
            printf("     %s", k ? "want" : "got ");
            for (int i = 0; i < 16; ++i)
                printf("%s%u", i % 3 ? " " : " | ", f[i]);
            puts("");
        }
    } else {
        puts("");
    }
}

static void check_only(id<MTLComputePipelineState> pso, int two, enum how how, MTLSize amount, MTLSize tg) {
    uint32_t n[4] = {(uint32_t)amount.width, (uint32_t)amount.height, 1, 0};
    if (how != THREADS) n[0] *= (uint32_t)tg.width, n[1] *= (uint32_t)tg.height;
    id<MTLBuffer> out = run(pso, how, amount, tg, n, 4);
    if (!out) return;
    const uint32_t *v = out.contents, want = two ? n[1] << 16 | n[0] : n[0];
    unsigned bad = 0;
    for (uint32_t i = 0; i < n[0] * n[1]; ++i)
        bad += v[i] != want;
    printf("%s grid size alone, %s: %u threads wrong (first %08x, want %08x)\n", bad ? "BAD " : "ok  ",
           kHow[how], bad, v[0], want);
    if (bad) gBad = 1;
}

int main(void) {
    @autoreleasepool {
        gDevice = MTLCreateSystemDefaultDevice();
        gQueue = [gDevice newCommandQueue];
        NSError *err = nil;
        id<MTLLibrary> lib = [gDevice newLibraryWithSource:kSource options:nil error:&err];
        id<MTLComputePipelineState> pso[3];
        NSString *const names[3] = {@"seen", @"only_grid", @"only_grid1"};
        for (int i = 0; i < 3; ++i) {
            pso[i] = lib ? [gDevice newComputePipelineStateWithFunction:[lib newFunctionWithName:names[i]]
                                                                  error:&err]
                         : nil;
            if (!pso[i]) {
                printf("BAD  %s: %s\nGRID_FAIL\n", names[i].UTF8String, err.localizedDescription.UTF8String);
                return 1;
            }
        }
        printf("%s\n", gDevice.name.UTF8String);
        check(pso[0], THREADS, MTLSizeMake(10, 7, 1), MTLSizeMake(4, 4, 1));
        check(pso[0], THREADS, MTLSizeMake(9, 5, 3), MTLSizeMake(4, 2, 2));
        check(pso[0], THREADS, MTLSizeMake(3, 2, 1), MTLSizeMake(8, 8, 1)); // smaller than one group
        check(pso[0], THREADS, MTLSizeMake(8, 8, 1), MTLSizeMake(4, 4, 1));
        check(pso[0], THREADS, MTLSizeMake(45, 21, 1), MTLSizeMake(32, 16, 1)); // over 256 threads in a group
        check(pso[0], GROUPS, MTLSizeMake(3, 2, 1), MTLSizeMake(4, 4, 1));
        check(pso[0], INDIRECT, MTLSizeMake(3, 2, 1), MTLSizeMake(4, 4, 1));
        check(pso[0], GROUPS, MTLSizeMake(2, 1, 1), MTLSizeMake(32, 16, 1));
        check_only(pso[1], 1, THREADS, MTLSizeMake(100, 37, 1), MTLSizeMake(32, 32, 1));
        check_only(pso[1], 1, GROUPS, MTLSizeMake(3, 2, 1), MTLSizeMake(32, 32, 1));
        check_only(pso[1], 1, INDIRECT, MTLSizeMake(3, 2, 1), MTLSizeMake(8, 8, 1));
        check_only(pso[2], 0, THREADS, MTLSizeMake(1000, 1, 1), MTLSizeMake(64, 1, 1));
        puts(gBad ? "GRID_FAIL" : "GRID_PASS");
        return gBad;
    }
}
