// Host test: the resource a texture was made from, as an M1 answers it. A texture with memory of its own has none, a view
// has its parent texture and a texture on a buffer has the buffer. The accelerator is the stand-in of webgl_host_test.m.
// "control" as second argument runs the same on this Mac's own device.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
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

static id root_of(id<MTLTexture> t) {
    return ((id(*)(id, SEL))objc_msgSend)(t, sel_registerName("rootResource"));
}

static void roots(id<MTLDevice> device) {
    MTLTextureDescriptor *d =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                           width:64
                                                          height:64
                                                       mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
    d.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [device newTextureWithDescriptor:d];
    id<MTLTexture> v = [t newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Uint];
    id<MTLTexture> w = [v newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm];
    CHECK(t && v && w, "a texture, a view and a view of the view");
    CHECK([t respondsToSelector:sel_registerName("rootResource")], "a texture has a rootResource");
    CHECK(!root_of(t), "a texture with memory of its own: none");
    CHECK(root_of(v) == t && v.parentTexture == t, "a view: the texture");
    // Apple names the view in between, the plug-in the texture that owns the memory; both name the parentTexture
    CHECK(root_of(w) && root_of(w) == w.parentTexture, "a view of a view: its parentTexture");

    id<MTLBuffer> b = [device newBufferWithLength:65536 options:MTLResourceStorageModeShared];
    id<MTLTexture> bt = [b newTextureWithDescriptor:d offset:0 bytesPerRow:256];
    id<MTLTexture> bv = [bt newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Uint];
    CHECK(bt && root_of(bt) == b && !bt.parentTexture, "a texture on a buffer: the buffer");
    CHECK(bv && root_of(bv) == bt && bv.buffer == b, "a view of it: the texture on the buffer");

    IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef) @{
        @"IOSurfaceWidth" : @64,
        @"IOSurfaceHeight" : @64,
        @"IOSurfaceBytesPerElement" : @4,
        @"IOSurfacePixelFormat" : @((unsigned)'BGRA')
    });
    id<MTLTexture> st = [device newTextureWithDescriptor:d iosurface:s plane:0];
    id<MTLTexture> sv = [st newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Uint];
    CHECK(st && !root_of(st), "a texture on an IOSurface: none");
    CHECK(sv && root_of(sv) == st, "a view of it: the texture on the IOSurface");
    if (s) CFRelease(s);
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
        roots(device);
        printf("%s\n", fails ? "FAILED" : "PASSED");
    }
    return fails != 0;
}
