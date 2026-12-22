// Host test: buffers of a placement heap at overlapping offsets share memory, as MPSGraph plans its tensors.
// The accelerator is the stand-in of webgl_host_test.m; the CPU's view and the GPU addresses are compared.
// "control" as second argument runs the same on this Mac's own device.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <mach/mach.h>
#import <objc/message.h>
#import <objc/runtime.h>
static int fails;
#define CHECK(c, ...)                                                                                        \
    do {                                                                                                     \
        const BOOL ok_ = (c);                                                                                \
        printf(ok_ ? "ok   " : "FAIL ");                                                                     \
        printf(__VA_ARGS__);                                                                                 \
        printf("\n");                                                                                        \
        if (!ok_) ++fails;                                                                                   \
    } while (0)
extern mach_port_t gWebGLHostAccelerator;

static void overlap(id<MTLDevice> device) {
    const MTLResourceOptions shared = MTLResourceStorageModeShared;
    MTLHeapDescriptor *d = [MTLHeapDescriptor new];
    d.type = MTLHeapTypePlacement;
    d.storageMode = MTLStorageModeShared;
    d.size = 1 << 20;
    id<MTLHeap> heap = [device newHeapWithDescriptor:d];
    CHECK(heap && heap.type == MTLHeapTypePlacement, "a shared placement heap of %lu bytes",
          (unsigned long)heap.size);
    const NSUInteger step = [device heapBufferSizeAndAlignWithLength:4096 options:shared].align;
    CHECK(step && !(65536 % step), "buffers can be placed at multiples of %lu", (unsigned long)step);

    // b starts in the middle of a, c is where a is
    id<MTLBuffer> a = [heap newBufferWithLength:131072 options:shared offset:0];
    id<MTLBuffer> b = [heap newBufferWithLength:131072 options:shared offset:65536];
    id<MTLBuffer> c = [heap newBufferWithLength:4096 options:shared offset:0];
    CHECK(a && b && c && a.heap == heap && b.heapOffset == 65536, "three buffers of it");
    if (!a || !b || !c) return;
    CHECK(b.gpuAddress == a.gpuAddress + 65536 && c.gpuAddress == a.gpuAddress,
          "the GPU sees the same memory");
    uint8_t *pa = a.contents, *pb = b.contents, *pc = c.contents;
    CHECK(pa && pb == pa + 65536 && pc == pa, "and so does the CPU");
    if (!pa || !pb || !pc) return;
    memset(pa, 0x11, a.length);
    memset(pb, 0x22, b.length);
    CHECK(pa[65535] == 0x11 && pa[65536] == 0x22 && pa[131071] == 0x22, "a write to one shows in the other");
    pc[5] = 0x33;
    CHECK(pa[5] == 0x33 && pa[4] == 0x11, "also for a small buffer in a large one");

    // memory outlives the buffer that wrote it, which is how a plan hands a tensor on
    b = nil;
    id<MTLBuffer> e = [heap newBufferWithLength:256 options:shared offset:65536];
    CHECK(((uint8_t *)e.contents)[0] == 0x22, "a later buffer finds what an earlier one left");
}

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    @autoreleasepool {
        id<MTLDevice> device;
        if (argc > 2 && !strcmp(argv[2], "control")) {
            device = MTLCreateSystemDefaultDevice();
        } else {
            if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) {
                printf("dlopen failed: %s\n", dlerror());
                return 2;
            }
            mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &gWebGLHostAccelerator);
            device = ((id(*)(id, SEL, mach_port_t))objc_msgSend)([objc_getClass(MALUM_DEVICE_CLASS) alloc],
                                                                 sel_registerName("initWithAcceleratorPort:"),
                                                                 gWebGLHostAccelerator);
        }
        if (!device) return 1;
        overlap(device);
        printf("%s\n", fails ? "FAILED" : "PASSED");
    }
    return fails != 0;
}
