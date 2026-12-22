// The surfaces that a command buffer of WindowServer samples count as in use until it has completed, so
// that a video's or window's surface pool does not hand them out again. Run under the name WindowServer
// ("ws"), and as an application ("app"), where nothing is held.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>

@interface NSObject (Device)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end

static int fails = 0;
#define CHECK(c, ...)                                                                                        \
    do {                                                                                                     \
        const int good = !!(c);                                                                              \
        printf(good ? "ok   " : "FAIL ");                                                                    \
        printf(__VA_ARGS__);                                                                                 \
        printf("\n");                                                                                        \
        fails += !good;                                                                                      \
    } while (0)

static void *ivar(id o, const char *n) {
    Ivar v = class_getInstanceVariable(object_getClass(o), n);
    return v ? (uint8_t *)(__bridge void *)o + ivar_getOffset(v) : NULL;
}
// Owned like any object; 'field' is set without a retain, so it is cleared before the object goes.
static id make(const char *cls, const char *field, const void *value) {
    id o = [objc_getClass(cls) alloc];
    if (field) *(const void **)ivar(o, field) = value;
    return o;
}
static IOSurfaceRef surface(void) {
    return IOSurfaceCreate((__bridge CFDictionaryRef) @{
        (id)kIOSurfaceWidth : @64,
        (id)kIOSurfaceHeight : @64,
        (id)kIOSurfaceBytesPerElement : @4,
        (id)kIOSurfacePixelFormat : @((uint32_t)'BGRA')
    });
}

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    @autoreleasepool {
        if (argc < 3 || !dlopen(argv[1], RTLD_NOW)) {
            printf("dlopen failed: %s\n", dlerror());
            return 2;
        }
        const BOOL ws = !strcmp(argv[2], "ws");
        // there is no GPU here, but the device looks at the process name before it finds that out
        id none = [[objc_getClass(MALUM_DEVICE_CLASS) alloc] initWithAcceleratorPort:MACH_PORT_NULL];
        CHECK(none == nil, "no GPU");
        IOSurfaceRef s[2] = {surface(), surface()};
        id tex[2];
        for (int i = 0; i < 2; i++)
            tex[i] = make("MalumV3DTexture", "_iosurface", s[i]);

        for (int how = 0; how < 2; how++) {
            id cb = nil;
            @autoreleasepool {
                cb = make("MalumV3DCommandBuffer", NULL, NULL);
                CHECK(cb != nil, "command buffer");
                id enc = make("MalumV3DRenderCommandEncoder", "_cb", (__bridge void *)cb);
                id cs = make("MalumV3DComputeCommandEncoder", "_cb", (__bridge void *)cb);
                CHECK(!IOSurfaceIsInUse(s[0]) && !IOSurfaceIsInUse(s[1]), "free before");
                for (int twice = 0; twice < 2; twice++)
                    ((void (*)(id, SEL, id, NSUInteger))objc_msgSend)(
                        enc, @selector(setFragmentTexture:atIndex:), tex[0], 0);
                [(id<MTLComputeCommandEncoder>)cs setTexture:tex[1] atIndex:0];
                CHECK(IOSurfaceIsInUse(s[0]) == ws, "a sampled surface is %s", ws ? "in use" : "left alone");
                CHECK(IOSurfaceIsInUse(s[1]) == ws, "a kernel's surface is %s", ws ? "in use" : "left alone");
                // unbinding does not end the use: the draw is already recorded
                ((void (*)(id, SEL, id, NSUInteger))objc_msgSend)(enc, @selector(setFragmentTexture:atIndex:),
                                                                  nil, 0);
                [(id<MTLComputeCommandEncoder>)cs setTexture:nil atIndex:0];
                CHECK(IOSurfaceIsInUse(s[0]) == ws && IOSurfaceIsInUse(s[1]) == ws, "still so when unbound");
                *(void **)ivar(enc, "_cb") = NULL;
                *(void **)ivar(cs, "_cb") = NULL;
            }
            __block BOOL ran = NO, held = YES;
            if (how == 0) {
                IOSurfaceRef first = s[0];
                [cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
                  ran = YES;
                  held = IOSurfaceIsInUse(first);
                }];
                [cb commit];
                [cb waitUntilCompleted];
                CHECK(ran && !held, "free when the completed handler runs");
            }
            cb = nil; // how == 1: never committed
            CHECK(!IOSurfaceIsInUse(s[0]) && !IOSurfaceIsInUse(s[1]), "free after %s",
                  how ? "a command buffer that was dropped" : "the commit");
        }
        for (int i = 0; i < 2; i++) {
            *(void **)ivar(tex[i], "_iosurface") = NULL;
            CFRelease(s[i]);
        }
        printf("%s\n", fails ? "FAILED" : "PASSED");
        return fails ? 1 : 0;
    }
}
