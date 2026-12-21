// selptr <selptr.metal>: pointers chosen at run time between thread arrays. One checksum line per kernel; compare with a Mac's.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
static uint32_t h(const void *p, size_t n) { uint32_t v = 2166136261u; const uint8_t *c = p; while (n--) v = (v ^ *c++) * 16777619u; return v; }
int main(int c, char **v) { @autoreleasepool { setbuf(stdout, 0); if (c < 2) return 2;
  id<MTLDevice> d = MTLCreateSystemDefaultDevice(); NSError *e = nil; int bad = 0;
  id<MTLLibrary> l = [d newLibraryWithSource:[NSString stringWithContentsOfFile:@(v[1]) encoding:4 error:nil] options:nil error:&e]; if (!l) { NSLog(@"%@", e); return 1; }
  id<MTLCommandQueue> q = [d newCommandQueue]; id<MTLBuffer> a = [d newBufferWithLength:1024 options:0], b = [d newBufferWithLength:1024 options:0];
  uint32_t x = 12345, *pa = a.contents, *pb = b.contents; for (int i = 0; i < 256; i++) { x = x * 1664525u + 1013904223u; pa[i] = x ^ (x >> 15); pb[i] = ~pa[i]; }
  for (NSString *n in @[@"sel_rw", @"phi_swap", @"sel_ptrs", @"sel_dot"]) {
    e = nil; id<MTLComputePipelineState> p = [d newComputePipelineStateWithFunction:[l newFunctionWithName:n] error:&e];
    if (!p) { printf("%s: no pipeline: %s\n", n.UTF8String, e.localizedDescription.UTF8String); bad = 1; continue; }
    id<MTLBuffer> o = [d newBufferWithLength:4096 * 4 options:0]; id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> k = [cb computeCommandEncoder];
    [k setComputePipelineState:p]; [k setBuffer:a offset:0 atIndex:0]; [k setBuffer:o offset:0 atIndex:1]; [k setBuffer:b offset:0 atIndex:2];
    [k dispatchThreads:MTLSizeMake(4096, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)]; [k endEncoding]; [cb commit]; [cb waitUntilCompleted];
    if (cb.error) bad = 1;
    const uint32_t *r = o.contents; printf("%s: %08x first %08x %08x %08x %s\n", n.UTF8String, h(r, 4096 * 4), r[0], r[1], r[2], cb.error ? cb.error.localizedDescription.UTF8String : ""); }
  return bad; } }
