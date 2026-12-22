// Host test: what Minecraft 26.x asks of the device, through MoltenVK or a Metal renderer of its own, without any V3D
// (the accelerator is the stand-in of webgl_host_test.m, nothing is drawn). Pipelines must build and views must exist:
//  1. the vertex formats of the game's own vertex layouts and of Sodium's;
//  2. sample(..., gradient2d()) and its array, bias and offset relatives, as the terrain filter uses them;
//  3. texture_buffer<int/uint/float> in the vertex stage (clouds, Sodium's section table), and textures on buffers;
//  4. the resource properties a renderer copies from a buffer into a view's descriptor.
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
static id<MTLDevice> gDevice;

static NSString *build(NSString *vertex, NSString *fragment, MTLVertexFormat format) {
    NSString *src = [NSString
        stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal;\n%@\n%@\n", vertex, fragment];
    NSError *e = nil;
    id<MTLLibrary> lib = [gDevice newLibraryWithSource:src options:nil error:&e];
    if (!lib) return e.localizedDescription ?: @"no library";
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:@"v"];
    d.fragmentFunction = [lib newFunctionWithName:@"f"];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    if (format) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = format;
        vd.attributes[0].bufferIndex = 16;
        vd.layouts[16].stride = 16;
        d.vertexDescriptor = vd;
    }
    id<MTLRenderPipelineState> p = [gDevice newRenderPipelineStateWithDescriptor:d error:&e];
    return p ? nil : e.localizedDescription ?: @"no pipeline";
}
static NSString *const FLAT = @"fragment float4 f() { return 1; }";
static NSString *const QUAD = @"struct O { float4 p [[position]]; float2 u; };\n"
                               "vertex O v(uint i [[vertex_id]]) { O o; o.u = float2(i & 1, i >> 1); "
                               "o.p = float4(o.u, 0, 1); return o; }";

static void vertex_formats(void) {
    static const struct {
        MTLVertexFormat f;
        const char *type, *what;
    } t[] = {
        {MTLVertexFormatFloat3, "float3", "Float3 (position)"},
        {MTLVertexFormatUChar4Normalized, "float4", "UChar4Normalized (colour)"},
        {MTLVertexFormatFloat2, "float2", "Float2 (texture coordinate)"},
        {MTLVertexFormatShort2, "int2", "Short2 (light and overlay)"},
        {MTLVertexFormatChar4Normalized, "float4", "Char4Normalized (normal)"},
        {MTLVertexFormatUShort2, "uint2", "UShort2 (Sodium)"},
        {MTLVertexFormatUChar4, "uint4", "UChar4 (Sodium)"},
        {MTLVertexFormatUInt2, "uint2", "UInt2 (Sodium)"},
        {MTLVertexFormatInt3, "int3", "Int3 (per draw)"},
    };
    for (unsigned i = 0; i < sizeof(t) / sizeof(*t); ++i) {
        NSString *v = [NSString
            stringWithFormat:@"struct I { %s a [[attribute(0)]]; };\nvertex float4 v(I i [[stage_in]]) { "
                              "return float4(float2(i.a.xy), 0, 1); }",
                             t[i].type];
        NSString *bad = build(v, FLAT, t[i].f);
        CHECK(!bad, "vertex format %s%s%s", t[i].what, bad ? ": " : "", bad.UTF8String ?: "");
    }
}
static void gradients(void) {
    static const char *const t[][2] = {
        {"texture2d<float>", "t.sample(s, i.u, gradient2d(dfdx(i.u), dfdy(i.u)))"},
        {"texture2d<float>", "t.sample(s, i.u, gradient2d(dfdx(i.u), dfdy(i.u)), int2(1, -1))"},
        {"texture2d_array<float>", "t.sample(s, i.u, 1, gradient2d(dfdx(i.u), dfdy(i.u)))"},
        {"texture2d<half>", "float4(t.sample(s, i.u, gradient2d(dfdx(i.u), dfdy(i.u))))"},
    };
    for (unsigned i = 0; i < sizeof(t) / sizeof(*t); ++i) {
        NSString *f = [NSString stringWithFormat:@"fragment float4 f(O i [[stage_in]], %s t [[texture(0)]], "
                                                  "sampler s [[sampler(0)]]) { return %s; }",
                                                 t[i][0], t[i][1]];
        NSString *bad = build(QUAD, f, MTLVertexFormatInvalid);
        CHECK(!bad, "%s %s%s%s", t[i][0], t[i][1], bad ? ": " : "", bad.UTF8String ?: "");
    }
}
static void buffer_textures(void) {
    static const struct {
        const char *type;
        MTLPixelFormat f;
        NSUInteger bpp;
    } t[] = {{"int", MTLPixelFormatR8Sint, 1},
             {"int", MTLPixelFormatR32Sint, 4},
             {"uint", MTLPixelFormatRGBA32Uint, 16},
             {"float", MTLPixelFormatRGBA8Unorm, 4}};
    id<MTLBuffer> b = [gDevice newBufferWithLength:1 << 20 options:MTLResourceStorageModeShared];
    CHECK(b.resourceOptions == (MTLResourceHazardTrackingModeTracked | MTLResourceStorageModeShared),
          "a shared buffer's resource options are %#lx", (unsigned long)b.resourceOptions);
    CHECK(b.hazardTrackingMode == MTLHazardTrackingModeTracked, "and it is hazard tracked");
    for (unsigned i = 0; i < sizeof(t) / sizeof(*t); ++i) {
        NSString *v =
            [NSString stringWithFormat:@"vertex float4 v(uint i [[vertex_id]], texture_buffer<%s> b "
                                        "[[texture(0)]]) { return float4(b.read(i)); }",
                                       t[i].type];
        NSString *bad = build(v, FLAT, MTLVertexFormatInvalid);
        CHECK(!bad, "texture_buffer<%s> in the vertex stage%s%s", t[i].type, bad ? ": " : "",
              bad.UTF8String ?: "");
        const NSUInteger n = 5000; /* more texels than one row of ours holds */
        MTLTextureDescriptor *d =
            [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:t[i].f
                                                                   width:n
                                                         resourceOptions:b.resourceOptions
                                                                   usage:MTLTextureUsageShaderRead];
        id<MTLTexture> x = [b newTextureWithDescriptor:d offset:256 bytesPerRow:n * t[i].bpp];
        CHECK(x && x.textureType == MTLTextureTypeTextureBuffer && x.width == n && x.height == 1 &&
                  x.buffer == b && x.bufferOffset == 256,
              "its texture on a buffer (format %lu): type %lu, %lu x %lu", (unsigned long)t[i].f,
              (unsigned long)x.textureType, (unsigned long)x.width, (unsigned long)x.height);
    }
}
int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    @autoreleasepool {
        if (argc > 2 && !strcmp(argv[2], "control")) {
            gDevice = MTLCreateSystemDefaultDevice();
        } else {
            if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) {
                printf("dlopen failed: %s\n", dlerror());
                return 2;
            }
            mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &gWebGLHostAccelerator);
            gDevice = ((id (*)(id, SEL, mach_port_t))objc_msgSend)(
                [objc_getClass(MALUM_DEVICE_CLASS) alloc], sel_registerName("initWithAcceleratorPort:"),
                gWebGLHostAccelerator);
        }
        if (!gDevice) return 1;
        vertex_formats();
        gradients();
        buffer_textures();
        printf("%s\n", fails ? "FAILED" : "PASSED");
    }
    return fails != 0;
}
