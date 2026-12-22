// Host test of occlusion queries in the application render encoder: which places in the
// visibilityResultBuffer a pass names, what is refused, and what is written there for given sample
// counts, as Apple's GPU writes it. The V3D back end is not there on this Mac, so the pass itself
// fails and the test clears that and puts the counts in. Counting: tests/graphics/test_occlusion.c.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
static int fails = 0;
#define CHECK(c, ...)                                                                                        \
    do {                                                                                                     \
        if (c)                                                                                               \
            printf("ok   " __VA_ARGS__);                                                                     \
        else {                                                                                               \
            printf("FAIL " __VA_ARGS__);                                                                     \
            ++fails;                                                                                         \
        }                                                                                                    \
        printf("\n");                                                                                        \
    } while (0)
static void *ivar_ptr(id o, const char *name) {
    Ivar iv = class_getInstanceVariable(object_getClass(o), name);
    return iv ? (uint8_t *)(__bridge void *)o + ivar_getOffset(iv) : NULL;
}
struct place {
    NSUInteger offset;
    uint64_t samples;
    BOOL any;
}; // struct rv_visibility
static id<MTLCommandBuffer> cb;
static id<MTLRenderCommandEncoder> encoder(id<MTLCommandQueue> q, id<MTLTexture> rt, id<MTLBuffer> results,
                                           NSInteger type) {
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = rt;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.visibilityResultBuffer = results;
    SEL set = NSSelectorFromString(@"setVisibilityResultType:");
    if (type && [rp respondsToSelector:set]) ((void (*)(id, SEL, NSInteger))objc_msgSend)(rp, set, type);
    cb = [q commandBuffer];
    return [cb renderCommandEncoderWithDescriptor:rp];
}
// the call on an encoder without errors so far; the error it leaves, "" for none but the missing back end
static NSString *name_place(id<MTLRenderCommandEncoder> e, MTLVisibilityResultMode mode, NSUInteger offset) {
    char *err = ivar_ptr(cb, "_rvErr");
    BOOL *failed = ivar_ptr(e, "_failed");
    *failed = NO;
    err[0] = 0;
    [e setVisibilityResultMode:mode offset:offset];
    NSString *s = @(err);
    err[0] = 0;
    *failed = NO;
    return [s containsString:@"out of memory"] ? @"" : s; // mfrp_pass_count without a pass
}
static void store(id<MTLRenderCommandEncoder> e) {
    ((void (*)(id, SEL))objc_msgSend)(e, NSSelectorFromString(@"rvStoreVisibility"));
}
int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    @autoreleasepool {
        if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) {
            printf("dlopen failed: %s\n", dlerror());
            return 2;
        }
        id<MTLDevice> dev =
            (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass(MALUM_DEVICE_CLASS), 0));
        id<MTLCommandQueue> q = [dev newCommandQueue];
        MTLTextureDescriptor *td =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                               width:16
                                                              height:16
                                                           mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLBuffer> b = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        uint64_t *v = b.contents;
        CHECK(rt && v, "a target and a result buffer");
        if (!v) return 1;
        id<MTLRenderCommandEncoder> e = encoder(q, rt, b, 0);
        struct place **places = e ? ivar_ptr(e, "_vis") : NULL;
        uint32_t *n = e ? ivar_ptr(e, "_nvis") : NULL;
        CHECK(places && n && ivar_ptr(e, "_failed") && ivar_ptr(cb, "_rvErr"),
              "the encoder's list of places");
        if (!places || !n) return 1;

        CHECK(!name_place(e, MTLVisibilityResultModeCounting, 8).length &&
                  !name_place(e, MTLVisibilityResultModeDisabled, 0).length &&
                  !name_place(e, MTLVisibilityResultModeBoolean, 56).length &&
                  !name_place(e, MTLVisibilityResultModeBoolean, 24).length &&
                  !name_place(e, MTLVisibilityResultModeCounting, 8).length,
              "places in the buffer are taken, the last 8 bytes too");
        CHECK(*n == 3 && (*places)[0].offset == 8 && (*places)[1].offset == 56 && (*places)[2].offset == 24 &&
                  !(*places)[0].any && (*places)[1].any,
              "each place once, with its mode (%u)", *n);
        CHECK(name_place(e, MTLVisibilityResultModeCounting, 64).length &&
                  name_place(e, MTLVisibilityResultModeCounting, 12).length &&
                  name_place(e, MTLVisibilityResultModeCounting, ~(NSUInteger)7).length && *n == 3,
              "outside the buffer and off the 8-byte grid: refused");

        memset(v, 0xaa, 64);
        (*places)[0].samples = 0x100000001ull;
        (*places)[1].samples = 300;
        store(e);
        CHECK(v[1] == 0x100000001ull && v[7] == 1 && v[3] == 0,
              "a count in 64 bits, a boolean as 1, a place nothing was drawn for as 0");
        BOOL kept = YES;
        for (int i = 0; i < 8; i++)
            if (i != 1 && i != 3 && i != 7 && v[i] != 0xaaaaaaaaaaaaaaaaull) kept = NO;
        CHECK(kept, "the rest of the buffer is left alone");

        id<MTLRenderCommandEncoder> a = encoder(q, rt, b, 1);
        if (*(BOOL *)ivar_ptr(a, "_visAdd")) {
            struct place **p = ivar_ptr(a, "_vis");
            memset(v, 0, 64);
            v[1] = 5;
            v[2] = 0;
            v[3] = 1;
            (void)name_place(a, MTLVisibilityResultModeCounting, 8);
            (void)name_place(a, MTLVisibilityResultModeBoolean, 16);
            (void)name_place(a, MTLVisibilityResultModeBoolean, 24);
            (*p)[0].samples = 4;
            (*p)[1].samples = 9;
            store(a);
            CHECK(v[1] == 9 && v[2] == 1 && v[3] == 1,
                  "MTLVisibilityResultTypeAccumulate adds to what is there");
        } else
            printf("     (this macOS has no visibilityResultType)\n");

        id<MTLRenderCommandEncoder> none = encoder(q, rt, nil, 0);
        CHECK(
            [name_place(none, MTLVisibilityResultModeBoolean, 0) containsString:@"no visibilityResultBuffer"],
            "without a buffer: refused");
        CHECK(!name_place(none, MTLVisibilityResultModeDisabled, 0).length,
              "switching it off without a buffer: fine");
        [e endEncoding];
        [a endEncoding];
        [none endEncoding];
        printf(fails ? "%d FAILED\n" : "PASSED\n", fails);
        return fails != 0;
    }
}
